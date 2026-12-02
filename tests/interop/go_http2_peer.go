package main

import (
	"bytes"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"strings"
	"time"
)

func serve() error {
	protocols := new(http.Protocols)
	protocols.SetUnencryptedHTTP2(true)
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return err
	}
	fmt.Println(listener.Addr().String())
	server := &http.Server{
		Protocols:         protocols,
		ReadHeaderTimeout: 5 * time.Second,
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if r.ProtoMajor != 2 {
				http.Error(w, r.Proto, http.StatusHTTPVersionNotSupported)
				return
			}
			fmt.Fprintln(w, "hello from Go")
		}),
	}
	return server.Serve(listener)
}

func check(base, ca string) error {
	protocols := new(http.Protocols)
	protocols.SetUnencryptedHTTP2(true)
	protocols.SetHTTP2(true)
	transport := &http.Transport{Protocols: protocols}
	if ca != "" {
		pem, err := os.ReadFile(ca)
		if err != nil {
			return err
		}
		roots := x509.NewCertPool()
		if !roots.AppendCertsFromPEM(pem) {
			return fmt.Errorf("invalid test CA %s", ca)
		}
		transport.TLSClientConfig = &tls.Config{RootCAs: roots}
	}
	defer transport.CloseIdleConnections()
	client := &http.Client{Transport: transport, Timeout: 5 * time.Second}
	payload := bytes.Repeat([]byte("Go/PACE HTTP/2\x00"), 12000)
	for _, path := range []string{"/", "/echo"} {
		var response *http.Response
		var err error
		expected := []byte("hello from PACE\n")
		if path == "/echo" {
			response, err = client.Post(base+path, "application/octet-stream", bytes.NewReader(payload))
			expected = payload
		} else {
			response, err = client.Get(base + path)
		}
		if err != nil {
			return err
		}
		body, err := io.ReadAll(response.Body)
		response.Body.Close()
		if err != nil {
			return err
		}
		if response.ProtoMajor != 2 || response.StatusCode != 200 || !bytes.Equal(body, expected) {
			return fmt.Errorf("%s: unexpected %s, status %d, body size %d", path, response.Proto, response.StatusCode, len(body))
		}
	}
	fmt.Printf("Go -> PACE (%s): GET and POST passed\n", strings.SplitN(base, ":", 2)[0])
	return nil
}

func main() {
	if len(os.Args) == 2 && os.Args[1] == "serve" {
		log.Fatal(serve())
	}
	if len(os.Args) != 3 {
		log.Fatal("usage: go_http2_peer serve | <PACE URL> <CA path or empty>")
	}
	if err := check(os.Args[1], os.Args[2]); err != nil {
		log.Fatal(err)
	}
}
