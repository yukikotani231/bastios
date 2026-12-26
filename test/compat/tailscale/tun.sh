# Two nodes of a tailnet on one machine, for the Go lane (go.txt), run as
# `sh /disk/ts/tun.sh`: node a on a TUN device, as tailscaled runs by
# default, and node b with its network stack in user space, which node a's
# programs reach through its HTTP proxy. The control server, the relay and
# the STUN server are tsctl's, on this machine too. Prints what worked.
B=/disk/busybox
T=/disk/ts
export HOME=/tmp
d=/tmp/tst
$B mkdir -p $d/a $d/b $d/www
echo hello from the tailnet > $d/www/x
$B dd if=/dev/urandom of=$d/www/big bs=1M count=2 2>/dev/null
$T/tsctl -host 10.0.2.15 -listen 0.0.0.0 > $d/ctl.log 2>&1 &
s=$!
$T/tailscaled --no-logs-no-support --state=$d/a/state --socket=$d/a/sock --port=41641 > $d/a/log 2>&1 &
a=$!
$T/tailscaled --no-logs-no-support --tun=userspace-networking --state=$d/b/state --socket=$d/b/sock --port=41642 --outbound-http-proxy-listen=127.0.0.1:1056 > $d/b/log 2>&1 &
b=$!
i=0
until [ -S $d/a/sock ] && [ -S $d/b/sock ] && $B wget -q -O /dev/null http://10.0.2.15:3340/key; do
  i=$((i+1))
  [ $i -gt 120 ] && break
  $B sleep 1
done
for n in a b; do
  $T/tailscale --socket=$d/$n/sock up --login-server=http://10.0.2.15:3340 --hostname=node$n --timeout=120s 2>/dev/null
  echo "node $n is up: $?"
done
ipa=$($T/tailscale --socket=$d/a/sock ip -4)
ipb=$($T/tailscale --socket=$d/b/sock ip -4)
$B ip addr show tailscale0 | $B grep -q "inet $ipa/32" && echo "tailscale0 has node a's address"
$B ip route | $B grep -q "^$ipb dev tailscale0" && echo "node b is routed to it"
$T/tailscale --socket=$d/a/sock ping -c 5 $ipb > $d/ping 2>&1
echo "tailscale ping: $?"
$B ping -c 5 -W 10 $ipb > $d/ping 2>&1
echo "ping: $?"
$T/tsctl serve :8080 $d/www > /dev/null 2>&1 &
h=$!
$B sleep 1
echo "a from b: $($B wget -q -T 60 -O - http://$ipb:8080/x)"
echo "b from a: $(http_proxy=http://127.0.0.1:1056 $B wget -q -T 60 -O - http://$ipa:8080/x)"
$B wget -q -T 60 -O $d/big1 http://$ipb:8080/big
$B cmp $d/www/big $d/big1 && echo "2 MiB from b to a"
http_proxy=http://127.0.0.1:1056 $B wget -q -T 60 -O $d/big2 http://$ipa:8080/big
$B cmp $d/www/big $d/big2 && echo "2 MiB from a to b"
# Idle, node a uses little of a processor: at most a fifth of one over 5 s.
ticks() { set -- $($B cut -d' ' -f14,15 /proc/$a/stat); echo $(($1+$2)); }
$B sleep 3
t=$(ticks)
$B sleep 5
u=$(($(ticks)-t))
if [ $u -le 100 ]; then echo "idle"; else echo "node a used $u ticks in 5 s"; fi
kill $a $b $s $h
wait $a
$B ip link show tailscale0 > /dev/null 2>&1 || echo "tailscale0 went with node a"
$B rm -rf $d
echo done
