package main

import (
	"crypto/tls"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"runtime"
	"strconv"
	"strings"

	"github.com/gorilla/websocket"
	"golang.org/x/net/http2"
	"golang.org/x/net/http2/h2c"
)

var upgrade = websocket.Upgrader{}
var payload = strings.Repeat("x", 4096)

func echoWS(w http.ResponseWriter, r *http.Request) {
	c, err := upgrade.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	defer c.Close()
	for {
		typ, data, err := c.ReadMessage()
		if err != nil || c.WriteMessage(typ, data) != nil {
			return
		}
	}
}

func respond(w http.ResponseWriter, r *http.Request) {
	size := 64
	switch r.URL.Path {
	case "/64.bin":
	case "/4096.bin":
		size = 4096
	default:
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("Content-Length", strconv.Itoa(size))
	io.WriteString(w, payload[:size])
}

func echoTCP(c net.Conn) {
	defer c.Close()
	buf := make([]byte, 65536)
	for {
		n, err := c.Read(buf)
		if err != nil {
			return
		}
		if _, err = c.Write(buf[:n]); err != nil {
			return
		}
	}
}

func main() {
	mode := os.Args[1]
	workers, err := strconv.Atoi(os.Args[3])
	if err != nil {
		log.Fatal(err)
	}
	runtime.GOMAXPROCS(workers)
	listener, err := net.Listen("tcp4", "127.0.0.1:"+os.Args[2])
	if err != nil {
		log.Fatal(err)
	}
	if mode == "tcp" {
		for {
			conn, err := listener.Accept()
			if err != nil {
				log.Fatal(err)
			}
			go echoTCP(conn)
		}
	}
	server := &http.Server{Handler: http.HandlerFunc(respond)}
	switch mode {
	case "ws":
		server.Handler = http.HandlerFunc(echoWS)
	case "h2":
		server.Handler = h2c.NewHandler(server.Handler, &http2.Server{})
	}
	if strings.HasSuffix(mode, "-tls") {
		server.TLSConfig = &tls.Config{MinVersion: tls.VersionTLS13, MaxVersion: tls.VersionTLS13,
			CurvePreferences: []tls.CurveID{tls.X25519}, SessionTicketsDisabled: true}
		if mode == "h2-tls" {
			if err := http2.ConfigureServer(server, &http2.Server{}); err != nil {
				log.Fatal(err)
			}
		}
		log.Fatal(server.ServeTLS(listener, os.Args[4], os.Args[5]))
	}
	log.Fatal(server.Serve(listener))
}
