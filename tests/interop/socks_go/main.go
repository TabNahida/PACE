package main

import (
	"fmt"
	"io"
	"net"
	"os"
	"strings"
	"time"

	"golang.org/x/net/proxy"
)

func main() {
	dialer, err := proxy.SOCKS5("tcp", os.Args[1], nil, &net.Dialer{Timeout: 8 * time.Second})
	if err != nil {
		panic(err)
	}
	conn, err := dialer.Dial("tcp", os.Args[2])
	if err != nil {
		panic(err)
	}
	defer conn.Close()
	if err := conn.SetDeadline(time.Now().Add(8 * time.Second)); err != nil {
		panic(err)
	}
	if _, err := fmt.Fprint(conn, "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n"); err != nil {
		panic(err)
	}
	data, err := io.ReadAll(conn)
	if err != nil {
		panic(err)
	}
	if !strings.HasSuffix(string(data), "pace-socks\n") {
		panic("wrong response")
	}
}
