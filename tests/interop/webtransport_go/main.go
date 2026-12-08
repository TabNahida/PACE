// A webtransport-go peer for tests/interop/webtransport_peers.py. Both modes run the same exchange as
// tests/interop/webtransport_peer.cpp: the client checks protocol negotiation, a bidirectional echo, a
// unidirectional request answered on a server stream, a datagram echo and a server-opened stream, then closes the
// session with code 42 and "done", which the server checks.
package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"sync/atomic"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
	"github.com/quic-go/webtransport-go"
)

func serve(session *webtransport.Session) error {
	ctx := session.Context()
	// A client stream reset with code 77 (RESET_STREAM_AT keeps its header) must reach this session.
	var resetSeen atomic.Bool
	go func() {
		for {
			str, err := session.AcceptStream(ctx)
			if err != nil {
				return
			}
			go func() {
				data, err := io.ReadAll(str)
				var reset *webtransport.StreamError
				if errors.As(err, &reset) {
					resetSeen.Store(reset.ErrorCode == 77)
					return
				}
				str.Write(data)
				str.Close()
			}()
		}
	}()
	go func() {
		for {
			str, err := session.AcceptUniStream(ctx)
			if err != nil {
				return
			}
			go func() {
				data, _ := io.ReadAll(str)
				reply, err := session.OpenUniStreamSync(ctx)
				if err != nil {
					return
				}
				reply.Write(append([]byte("uni:"), data...))
				reply.Close()
			}()
		}
	}()
	go func() {
		for {
			data, err := session.ReceiveDatagram(ctx)
			if err != nil {
				return
			}
			session.SendDatagram(data)
		}
	}()
	pushed, err := session.OpenStreamSync(ctx)
	if err != nil {
		return err
	}
	if _, err := pushed.Write([]byte("from server")); err != nil {
		return err
	}
	pushed.Close()
	reply, err := io.ReadAll(pushed)
	if err != nil || string(reply) != "reply" {
		return fmt.Errorf("server stream reply %q: %v", reply, err)
	}
	<-ctx.Done()
	// A closed session fails AcceptStream with the error that closed it.
	_, err = session.AcceptStream(context.Background())
	var closed *webtransport.SessionError
	if !errors.As(err, &closed) || closed.ErrorCode != 42 || closed.Message != "done" {
		return fmt.Errorf("unexpected session end: %v", err)
	}
	if !resetSeen.Load() {
		return errors.New("the client's stream reset with code 77 did not arrive")
	}
	return nil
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
	result := make(chan error, 1)
	h3 := &http3.Server{
		TLSConfig: http3.ConfigureTLSConfig(&tls.Config{Certificates: []tls.Certificate{key}}),
		QUICConfig: &quic.Config{
			EnableDatagrams:                  true,
			EnableStreamResetPartialDelivery: true,
		},
	}
	webtransport.ConfigureHTTP3Server(h3)
	peer := &webtransport.Server{H3: h3, ApplicationProtocols: []string{"test/1"}}
	defer peer.Close()
	h3.Handler = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		session, err := peer.Upgrade(w, r)
		if err != nil {
			result <- err
			return
		}
		result <- serve(session)
	})
	fmt.Println(socket.LocalAddr().(*net.UDPAddr).Port)
	go peer.Serve(socket)
	select {
	case err := <-result:
		return err
	case <-time.After(20 * time.Second):
		return errors.New("no session")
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
	_, port, _ := net.SplitHostPort(address)
	dialer := &webtransport.Transport{ApplicationProtocols: []string{"test/1", "test/2"}}
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	// Own the QUIC connection (Transport.Dial closes it as soon as the session ends) so that the server reads the
	// WT_CLOSE_SESSION before the connection closes, as draft 17 section 6 recommends.
	qconn, err := quic.DialAddr(
		ctx,
		address,
		&tls.Config{RootCAs: roots, ServerName: "localhost", NextProtos: []string{http3.NextProtoH3}},
		&quic.Config{EnableDatagrams: true, EnableStreamResetPartialDelivery: true, RequireStreamCreditRelease: true},
	)
	if err != nil {
		return err
	}
	defer qconn.CloseWithError(0, "")
	conn, err := dialer.NewClientConn(qconn)
	if err != nil {
		return err
	}
	response, session, err := conn.Dial(ctx, "https://localhost:"+port+"/wt", nil)
	if err != nil {
		return err
	}
	if response.StatusCode != 200 || session.SessionState().ApplicationProtocol != "test/1" {
		return fmt.Errorf("status %d, protocol %q", response.StatusCode, session.SessionState().ApplicationProtocol)
	}
	bidi, err := session.OpenStreamSync(ctx)
	if err != nil {
		return err
	}
	bidi.Write([]byte("hello"))
	bidi.Close()
	if data, err := io.ReadAll(bidi); err != nil || string(data) != "hello" {
		return fmt.Errorf("bidirectional echo %q: %v", data, err)
	}
	uni, err := session.OpenUniStreamSync(ctx)
	if err != nil {
		return err
	}
	uni.Write([]byte("ping"))
	uni.Close()
	// AcceptStream below takes the server's bidirectional stream, whenever it arrived.
	answer, err := session.AcceptUniStream(ctx)
	if err != nil {
		return err
	}
	if data, err := io.ReadAll(answer); err != nil || string(data) != "uni:ping" {
		return fmt.Errorf("unidirectional answer %q: %v", data, err)
	}
	echoed := false
	for attempt := 0; attempt < 20 && !echoed; attempt++ {
		session.SendDatagram([]byte("datagram"))
		wait, stop := context.WithTimeout(ctx, 200*time.Millisecond)
		data, err := session.ReceiveDatagram(wait)
		stop()
		echoed = err == nil && string(data) == "datagram"
	}
	if !echoed {
		return errors.New("no datagram echo")
	}
	pushed, err := session.AcceptStream(ctx)
	if err != nil {
		return err
	}
	if data, err := io.ReadAll(pushed); err != nil || string(data) != "from server" {
		return fmt.Errorf("server stream %q: %v", data, err)
	}
	pushed.Write([]byte("reply"))
	pushed.Close()
	// A stream reset by the client: the server must still see its session and code.
	doomed, err := session.OpenStreamSync(ctx)
	if err != nil {
		return err
	}
	doomed.Write([]byte("reset me"))
	doomed.CancelWrite(77)
	time.Sleep(200 * time.Millisecond)
	if err := session.CloseWithError(42, "done"); err != nil {
		return err
	}
	time.Sleep(500 * time.Millisecond)
	return nil
}

func main() {
	var err error
	switch {
	case len(os.Args) == 3 && os.Args[1] == "server":
		err = server(os.Args[2])
	case len(os.Args) == 4 && os.Args[1] == "client":
		err = client(os.Args[2], os.Args[3])
	default:
		err = errors.New("usage: webtransport-peer server CERTS | client CERTS HOST:PORT")
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
