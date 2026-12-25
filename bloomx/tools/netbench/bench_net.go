// tools/netbench/bench_net.go — Go driver for the cross-language TCP benchmark.
//
// Usage:
//
//	go run bench_net.go server <port>
//	go run bench_net.go client <port> <bytes> <rounds>
package main

import (
	"bytes"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"time"
)

func main() {
	if len(os.Args) < 3 {
		fmt.Fprintln(os.Stderr, "usage: bench_net server|client port [bytes] [rounds]")
		os.Exit(2)
	}
	port := os.Args[2]
	if os.Args[1] == "server" {
		ln, err := net.Listen("tcp", "127.0.0.1:"+port)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		conn, err := ln.Accept()
		if err != nil {
			os.Exit(1)
		}
		ln.Close()
		tcp := conn.(*net.TCPConn)
		tcp.SetNoDelay(true)

		// Phase 1: count until the last byte is 'K'
		buf := make([]byte, 65536)
		total := 0
		for {
			n, err := conn.Read(buf)
			if n > 0 {
				total += n
				if buf[n-1] == 'K' {
					break
				}
			}
			if err != nil {
				break
			}
		}
		conn.Write([]byte("K"))

		// Phase 2: echo 64-byte messages until "Q"
		m := make([]byte, 64)
		for {
			if _, err := io.ReadFull(conn, m); err != nil {
				break
			}
			if _, err := conn.Write(m); err != nil {
				break
			}
			if m[0] == 'Q' {
				break
			}
		}
		conn.Close()
		fmt.Println("server done", total)
		return
	}

	if os.Args[1] != "client" || len(os.Args) < 5 {
		fmt.Fprintln(os.Stderr, "usage: bench_net server|client port bytes rounds")
		os.Exit(2)
	}
	nbytes, _ := strconv.Atoi(os.Args[3])
	rounds, _ := strconv.Atoi(os.Args[4])

	conn, err := net.Dial("tcp", "127.0.0.1:"+port)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	conn.(*net.TCPConn).SetNoDelay(true)

	blk := bytes.Repeat([]byte("0123456789abcdef"), 4096)
	t0 := time.Now()
	sent := 0
	for sent < nbytes {
		if _, err := conn.Write(blk); err != nil {
			os.Exit(1)
		}
		sent += len(blk)
	}
	conn.Write([]byte("K"))
	ack := make([]byte, 1)
	if _, err := io.ReadFull(conn, ack); err != nil {
		os.Exit(1)
	}
	dt := time.Since(t0)
	fmt.Printf("THROUGHPUT %d %.9f\n", nbytes, dt.Seconds())

	msg := append([]byte("ping "), bytes.Repeat([]byte("x"), 59)...)
	rb := make([]byte, 64)
	t2 := time.Now()
	done := 0
	for i := 0; i < rounds; i++ {
		if _, err := conn.Write(msg); err != nil {
			break
		}
		if _, err := io.ReadFull(conn, rb); err != nil {
			break
		}
		done++
	}
	dt2 := time.Since(t2)
	fmt.Printf("LATENCY %d %.9f\n", done, dt2.Seconds())

	conn.Write([]byte("Q"))
	conn.Close()
	fmt.Println("client done")
}
