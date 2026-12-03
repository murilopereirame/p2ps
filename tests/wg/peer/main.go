// A WireGuard peer for the tunnel test, built on wireguard-go (the
// reference userspace implementation) with its gVisor netstack, so it needs
// no TUN device or root. Inside the tunnel it serves:
//   - TCP <tunnel-ip>:<port>  forwarded to -forward (the mock p2f server)
//   - UDP <tunnel-ip>:53      a DNS server that answers -name with the tunnel IP
package main

import (
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/netip"
	"os"
	"os/signal"
	"strings"

	"golang.zx2c4.com/wireguard/conn"
	"golang.zx2c4.com/wireguard/device"
	"golang.zx2c4.com/wireguard/tun/netstack"
)

func hexKey(b64 string) string {
	b, err := base64.StdEncoding.DecodeString(b64)
	if err != nil || len(b) != 32 {
		log.Fatalf("bad key %q", b64)
	}
	return hex.EncodeToString(b)
}

func main() {
	priv := flag.String("private", "", "this peer's private key (base64)")
	pub := flag.String("peer", "", "the client's public key (base64)")
	psk := flag.String("psk", "", "preshared key (base64, optional)")
	listen := flag.Int("listen", 51820, "UDP port")
	tunIP := flag.String("ip", "10.66.0.1", "this peer's tunnel address")
	clientIP := flag.String("client", "10.66.0.2/32", "the client's AllowedIPs")
	port := flag.Int("port", 8000, "TCP port inside the tunnel")
	forward := flag.String("forward", "127.0.0.1:18765", "where TCP connections go")
	name := flag.String("name", "files.wg", "DNS name answered with the tunnel address")
	flag.Parse()

	addr := netip.MustParseAddr(*tunIP)
	tdev, tnet, err := netstack.CreateNetTUN([]netip.Addr{addr}, nil, 1420)
	if err != nil {
		log.Fatal(err)
	}
	dev := device.NewDevice(tdev, conn.NewDefaultBind(), device.NewLogger(device.LogLevelError, "wg "))
	cfg := fmt.Sprintf("private_key=%s\nlisten_port=%d\npublic_key=%s\nallowed_ip=%s\n",
		hexKey(*priv), *listen, hexKey(*pub), *clientIP)
	if *psk != "" {
		cfg += "preshared_key=" + hexKey(*psk) + "\n"
	}
	if err := dev.IpcSet(cfg); err != nil {
		log.Fatal(err)
	}
	if err := dev.Up(); err != nil {
		log.Fatal(err)
	}

	l, err := tnet.ListenTCP(&net.TCPAddr{Port: *port})
	if err != nil {
		log.Fatal(err)
	}
	go func() {
		for {
			c, err := l.Accept()
			if err != nil {
				return
			}
			go func(c net.Conn) {
				defer c.Close()
				up, err := net.Dial("tcp", *forward)
				if err != nil {
					return
				}
				defer up.Close()
				go func() { io.Copy(up, c); up.(*net.TCPConn).CloseWrite() }()
				io.Copy(c, up)
			}(c)
		}
	}()

	u, err := tnet.ListenUDP(&net.UDPAddr{Port: 53})
	if err != nil {
		log.Fatal(err)
	}
	go serveDNS(u, *name, addr.As4())

	fmt.Println("ready")
	sig := make(chan os.Signal, 1)
	signal.Notify(sig, os.Interrupt)
	<-sig
	dev.Close()
}

// A minimal DNS server: A records for one name, NXDOMAIN for anything else.
func serveDNS(u net.PacketConn, name string, ip [4]byte) {
	buf := make([]byte, 1500)
	for {
		n, from, err := u.ReadFrom(buf)
		if err != nil {
			return
		}
		q := buf[:n]
		if n < 17 {
			continue
		}
		// Question name.
		var labels []string
		off := 12
		for off < n && q[off] != 0 {
			l := int(q[off])
			if off+1+l > n {
				break
			}
			labels = append(labels, string(q[off+1:off+1+l]))
			off += 1 + l
		}
		end := off + 5 // zero byte + qtype + qclass
		if end > n {
			continue
		}
		qtype := binary.BigEndian.Uint16(q[off+1:])
		resp := make([]byte, 0, 512)
		resp = append(resp, q[0], q[1], 0x81, 0x80, 0, 1, 0, 0, 0, 0, 0, 0)
		resp = append(resp, q[12:end]...)
		if strings.EqualFold(strings.Join(labels, "."), name) && qtype == 1 {
			resp[7] = 1 // one answer
			resp = append(resp, 0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4)
			resp = append(resp, ip[:]...)
		} else {
			resp[3] = 0x83 // NXDOMAIN
		}
		u.WriteTo(resp, from)
	}
}
