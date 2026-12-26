// tsctl: a control server, a DERP relay and a STUN server for a test tailnet.
package main

import (
	"context"
	"crypto/tls"
	"flag"
	"log"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"strconv"

	"tailscale.com/derp/derpserver"
	"tailscale.com/net/stunserver"
	"tailscale.com/tailcfg"
	"tailscale.com/tstest/integration/testcontrol"
	"tailscale.com/types/key"
)

func main() {
	if len(os.Args) == 4 && os.Args[1] == "serve" { // serve ADDR DIR: a web server for DIR (Alpine's BusyBox has none)
		log.Fatal(http.ListenAndServe(os.Args[2], http.FileServer(http.Dir(os.Args[3]))))
	}
	host := flag.String("host", "127.0.0.1", "address the nodes reach this server at")
	listen := flag.String("listen", "", "address to listen on (default: -host)")
	port := flag.Int("port", 3340, "control server port; the relay is on the next one and STUN on the one after")
	verbose := flag.Bool("v", false, "log")
	flag.Parse()
	if *listen == "" {
		*listen = *host
	}
	logf := func(string, ...any) {}
	if *verbose {
		logf = log.Printf
	}
	at := func(p int) string { return net.JoinHostPort(*listen, strconv.Itoa(p)) }
	d := derpserver.New(key.NewNode(), logf)
	ln, err := net.Listen("tcp", at(*port+1))
	if err != nil {
		log.Fatal(err)
	}
	relay := httptest.NewUnstartedServer(derpserver.Handler(d))
	relay.Listener.Close()
	relay.Listener = ln
	relay.Config.TLSNextProto = map[string]func(*http.Server, *tls.Conn, http.Handler){}
	relay.StartTLS()
	stun := stunserver.New(context.Background())
	if err := stun.Listen(at(*port + 2)); err != nil {
		log.Fatal(err)
	}
	go stun.Serve()
	c := &testcontrol.Server{
		Logf:             logf,
		Verbose:          *verbose,
		AllNodesSameUser: true,
		AllOnline:        true,
		ExplicitBaseURL:  "http://" + net.JoinHostPort(*host, strconv.Itoa(*port)),
		DERPMap: &tailcfg.DERPMap{Regions: map[tailcfg.DERPRegionID]*tailcfg.DERPRegion{1: {
			RegionID: 1, RegionCode: "test", Nodes: []*tailcfg.DERPNode{{
				Name: "t1", RegionID: 1, HostName: *host, IPv4: *host, IPv6: "none",
				DERPPort: *port + 1, STUNPort: *port + 2, InsecureForTests: true, STUNTestIP: *host,
			}}}}},
	}
	log.Printf("ready %s", c.ExplicitBaseURL)
	log.Fatal(http.ListenAndServe(at(*port), c))
}
