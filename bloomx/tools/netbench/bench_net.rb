#!/usr/bin/env ruby
# tools/netbench/bench_net.rb — Ruby driver for the cross-language TCP benchmark.
#
# Usage:
#   ruby bench_net.rb server <port>
#   ruby bench_net.rb client <port> <bytes> <rounds>
require "socket"

mode = ARGV[0]
port = ARGV[1].to_i

def read_exact(sock, n)
  buf = +""
  while buf.bytesize < n
    chunk = sock.read(n - buf.bytesize)
    return nil if chunk.nil? || chunk.empty?
    buf << chunk
  end
  buf
end

if mode == "server"
  ls = TCPServer.new("127.0.0.1", port)
  conn = ls.accept
  conn.setsockopt(Socket::IPPROTO_TCP, Socket::TCP_NODELAY, 1)
  ls.close
  conn.binmode

  total = 0
  loop do
    chunk = conn.readpartial(65536)
    total += chunk.bytesize
    break if chunk.getbyte(chunk.bytesize - 1) == 0x4b # 'K'
  end
  conn.write("K")

  loop do
    m = read_exact(conn, 64)
    break if m.nil?
    conn.write(m)
    break if m.getbyte(0) == 0x51 # 'Q'
  end
  conn.close
  puts "server done #{total}"
else
  nbytes = ARGV[2].to_i
  rounds = ARGV[3].to_i
  s = TCPSocket.new("127.0.0.1", port)
  s.setsockopt(Socket::IPPROTO_TCP, Socket::TCP_NODELAY, 1)
  s.binmode

  blk = "0123456789abcdef" * 4096
  t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  sent = 0
  while sent < nbytes
    s.write(blk)
    sent += blk.bytesize
  end
  s.write("K")
  read_exact(s, 1)
  t1 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  printf("THROUGHPUT %d %.9f\n", nbytes, t1 - t0)

  msg = "ping " + ("x" * 59)
  t2 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  done = 0
  rounds.times do
    s.write(msg)
    r = read_exact(s, 64)
    break if r.nil?
    done += 1
  end
  t3 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  printf("LATENCY %d %.9f\n", done, t3 - t2)

  s.write("Q")
  s.close
  puts "client done"
end
