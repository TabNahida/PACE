package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"github.com/quic-go/masque-go"
	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
	"github.com/yosida95/uritemplate/v3"
)

const path = "/.well-known/masque/udp/{target_host}/{target_port}/"
const payload = "masque interoperability"

func server(certs, target string) error {
	key, err := tls.LoadX509KeyPair(filepath.Join(certs, "localhost.pem"), filepath.Join(certs, "localhost-key.pem"))
	if err != nil {
		return err
	}
	socket, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer socket.Close()

	template := uritemplate.MustNew("https://" + socket.LocalAddr().String() + path)
	peer := &masque.Proxy{}
	defer peer.Close()
	endpoint, err := net.ResolveUDPAddr("udp", target)
	if err != nil {
		return err
	}
	service := &http3.Server{
		TLSConfig:       &tls.Config{Certificates: []tls.Certificate{key}},
		EnableDatagrams: true,
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			request, err := masque.ParseProxyRequest(r, template)
			if err != nil {
				http.Error(w, err.Error(), http.StatusBadRequest)
				return
			}
			// Keep the test proxy restricted to the harness's loopback UDP socket.
			if request.Target != target {
				http.Error(w, "unexpected target", http.StatusForbidden)
				return
			}
			conn, err := net.DialUDP("udp", nil, endpoint)
			if err != nil {
				http.Error(w, err.Error(), http.StatusBadGateway)
				return
			}
			defer conn.Close()
			if err := peer.ProxyConnectedSocket(w, request, conn); err != nil {
				fmt.Fprintln(os.Stderr, err)
			}
		}),
	}
	fmt.Println(socket.LocalAddr().(*net.UDPAddr).Port)
	return service.Serve(socket)
}

func client(certs, address, target string) error {
	pem, err := os.ReadFile(filepath.Join(certs, "ca.pem"))
	if err != nil {
		return err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		return fmt.Errorf("invalid test CA")
	}
	proxy := &masque.Transport{
		TLSClientConfig: &tls.Config{RootCAs: roots, NextProtos: []string{http3.NextProtoH3}},
		QUICConfig:      &quic.Config{EnableDatagrams: true},
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	template := uritemplate.MustNew("https://" + address + path)
	request, err := masque.NewRequest(ctx, template, target)
	if err != nil {
		return err
	}
	conn, _, err := proxy.Dial(request)
	if err != nil {
		return err
	}
	defer conn.Close()
	var buf [128]byte
	for attempt := 0; attempt < 4; attempt++ {
		if err := conn.SetReadDeadline(time.Now().Add(250 * time.Millisecond)); err != nil {
			return err
		}
		if _, err := conn.WriteTo([]byte(payload), conn.RemoteAddr()); err != nil {
			return err
		}
		n, _, err := conn.ReadFrom(buf[:])
		if err != nil {
			if network, ok := err.(net.Error); ok && network.Timeout() {
				continue
			}
			return err
		}
		if string(buf[:n]) != payload {
			return fmt.Errorf("unexpected echo %q", buf[:n])
		}
		return nil
	}
	return fmt.Errorf("no DATAGRAM echo after four sends")
}

func main() {
	var err error
	switch {
	case len(os.Args) == 4 && os.Args[1] == "server":
		err = server(os.Args[2], os.Args[3])
	case len(os.Args) == 5 && os.Args[1] == "client":
		err = client(os.Args[2], os.Args[3], os.Args[4])
	default:
		err = fmt.Errorf("usage: masque_go (server CERTS TARGET | client CERTS PROXY TARGET)")
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
