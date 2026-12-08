// A connect-ip-go peer for tests/interop/connect_ip_peers.py. The proxy assigns 192.0.2.2/32, advertises
// 198.51.100.0/24 and reflects every packet (source and destination exchanged); the client waits for both, sends a
// UDP packet from 192.0.2.2 to 198.51.100.7 and checks the reflection. connect-ip-go does not support template
// variables, so both use the template /vpn.
package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"net"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"time"

	connectip "github.com/quic-go/connect-ip-go"
	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
	"github.com/yosida95/uritemplate/v3"
)

// A UDP packet from 192.0.2.2 to 198.51.100.7 with a valid IPv4 header checksum and no UDP checksum.
func packet() []byte {
	b := []byte{
		0x45, 0, 0, 32, 0, 0, 0, 0, 64, 17, 0, 0,
		192, 0, 2, 2, 198, 51, 100, 7,
		0x30, 0x39, 0x30, 0x3a, 0, 12, 0, 0, 'p', 'i', 'n', 'g',
	}
	var sum uint32
	for i := 0; i < 20; i += 2 {
		sum += uint32(b[i])<<8 | uint32(b[i+1])
	}
	for sum>>16 != 0 {
		sum = sum&0xffff + sum>>16
	}
	b[10], b[11] = byte(^sum>>8), byte(^sum)
	return b
}

// Exchanging the addresses keeps both checksums valid.
func reflect(b []byte) []byte {
	out := append([]byte(nil), b...)
	copy(out[12:16], b[16:20])
	copy(out[16:20], b[12:16])
	return out
}

func server(certs string) error {
	key, err := tls.LoadX509KeyPair(filepath.Join(certs, "localhost.pem"), filepath.Join(certs, "localhost-key.pem"))
	if err != nil {
		return err
	}
	socket, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer socket.Close()
	template := uritemplate.MustNew("https://" + socket.LocalAddr().String() + "/vpn")
	result := make(chan error, 1)
	peer := &connectip.Proxy{}
	service := &http3.Server{
		TLSConfig:       http3.ConfigureTLSConfig(&tls.Config{Certificates: []tls.Certificate{key}}),
		QUICConfig:      &quic.Config{EnableDatagrams: true},
		EnableDatagrams: true,
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			request, err := connectip.ParseProxyRequest(r, template)
			if err != nil {
				http.Error(w, err.Error(), http.StatusBadRequest)
				result <- err
				return
			}
			conn, err := peer.Proxy(w, request)
			if err != nil {
				result <- err
				return
			}
			defer conn.Close()
			if err := conn.AssignAddresses([]netip.Prefix{netip.MustParsePrefix("192.0.2.2/32")}); err != nil {
				result <- err
				return
			}
			if err := conn.AdvertiseRoute([]connectip.IPRoute{{
				StartIP: netip.MustParseAddr("198.51.100.0"),
				EndIP:   netip.MustParseAddr("198.51.100.255"),
			}}); err != nil {
				result <- err
				return
			}
			buffer := make([]byte, 2048)
			reflected := 0
			for {
				n, err := conn.ReadPacket(buffer)
				if err != nil {
					if reflected == 0 {
						result <- fmt.Errorf("no packet reflected: %w", err)
					} else {
						result <- nil
					}
					return
				}
				if _, err := conn.WritePacket(reflect(buffer[:n])); err != nil {
					result <- err
					return
				}
				reflected++
			}
		}),
	}
	fmt.Println(socket.LocalAddr().(*net.UDPAddr).Port)
	go service.Serve(socket)
	defer service.Close()
	select {
	case err := <-result:
		return err
	case <-time.After(20 * time.Second):
		return errors.New("no tunnel")
	}
}

func client(certs, address string) error {
	pem, err := os.ReadFile(filepath.Join(certs, "ca.pem"))
	if err != nil {
		return err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		return errors.New("invalid test CA")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	request, err := connectip.NewRequest(ctx, uritemplate.MustNew("https://"+address+"/vpn"))
	if err != nil {
		return err
	}
	transport := &connectip.Transport{
		TLSClientConfig: &tls.Config{RootCAs: roots, ServerName: "localhost", NextProtos: []string{http3.NextProtoH3}},
	}
	conn, response, err := transport.Dial(request)
	if err != nil {
		return err
	}
	defer conn.Close()
	if response.StatusCode != http.StatusOK {
		return fmt.Errorf("status %d", response.StatusCode)
	}
	assigned, err := conn.ReceiveAddressAssignment(ctx)
	if err != nil {
		return err
	}
	if len(assigned) != 1 || assigned[0].IPPrefix != netip.MustParsePrefix("192.0.2.2/32") {
		return fmt.Errorf("assigned %v", assigned)
	}
	routes, err := conn.Routes(ctx)
	if err != nil {
		return err
	}
	if len(routes) != 1 || routes[0].StartIP != netip.MustParseAddr("198.51.100.0") {
		return fmt.Errorf("routes %v", routes)
	}
	sent := packet()
	buffer := make([]byte, 2048)
	for attempt := 0; attempt < 20; attempt++ {
		if _, err := conn.WritePacket(sent); err != nil {
			return err
		}
		received := make(chan []byte, 1)
		go func() {
			n, err := conn.ReadPacket(buffer)
			if err == nil {
				received <- append([]byte(nil), buffer[:n]...)
			}
		}()
		select {
		case answer := <-received:
			// PACE leaves the TTL to the application, so the reflection is exact.
			if string(answer) != string(reflect(sent)) {
				return fmt.Errorf("unexpected reflection %x", answer)
			}
			return nil
		case <-time.After(200 * time.Millisecond):
		}
	}
	return errors.New("no reflection")
}

func main() {
	var err error
	switch {
	case len(os.Args) == 3 && os.Args[1] == "server":
		err = server(os.Args[2])
	case len(os.Args) == 4 && os.Args[1] == "client":
		err = client(os.Args[2], os.Args[3])
	default:
		err = errors.New("usage: connect-ip-peer server CERTS | client CERTS HOST:PORT")
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
