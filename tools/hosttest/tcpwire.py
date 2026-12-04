#!/usr/bin/env python3
"""Act as the wire for tools/hosttest/tcpharness.

Answers ARP, completes the TCP handshake, reads the HTTP request, then sends a
response and closes.  Every incoming frame's IP and TCP checksums are
recomputed here from scratch, so a bad checksum in tcp_send() shows up as
"BAD" instead of as a mystery timeout.

The sender honours the window the client advertises and retransmits from
snd_una when nothing is acknowledged, which is what makes the "big" mode a
real test of the client's receive buffer and window updates.

  python3 tools/hosttest/tcpwire.py              small response
  python3 tools/hosttest/tcpwire.py big          60 KB, Content-Length
  python3 tools/hosttest/tcpwire.py chunked      60 KB, chunked encoding
  python3 tools/hosttest/tcpwire.py close        60 KB, no framing, FIN
  python3 tools/hosttest/tcpwire.py dropsyn      drop the first SYN
  python3 tools/hosttest/tcpwire.py dropdata     drop the first data segment
  python3 tools/hosttest/tcpwire.py dropmid      drop one segment mid-transfer
"""
import os, struct, subprocess, sys, time, select

GW = "10.9.9.1"
GUEST = "10.9.9.2"
SERVER_MAC = bytes.fromhex("525400aabb01")
GUEST_MAC = bytes.fromhex("525400aabb02")
PORT = 80
MSS = 1200


def cksum(data):
    if len(data) % 2:
        data += b"\x00"
    s = 0
    for i in range(0, len(data), 2):
        s += (data[i] << 8) | data[i + 1]
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def ip2b(s):
    return bytes(int(x) for x in s.split("."))


def frame(dst, src, etype, payload):
    return dst + src + struct.pack("!H", etype) + payload


def ip4(src, dst, proto, payload, ident=1):
    hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), ident,
                      0x4000, 64, proto, 0, ip2b(src), ip2b(dst))
    hdr = hdr[:10] + struct.pack("!H", cksum(hdr)) + hdr[12:]
    return hdr + payload


def tcp(src, dst, sport, dport, seq, ack, flags, win, data=b""):
    hdr = struct.pack("!HHIIBBHHH", sport, dport, seq, ack, 0x50, flags,
                      win, 0, 0)
    pseudo = (ip2b(src) + ip2b(dst) +
              struct.pack("!BBH", 0, 6, len(hdr) + len(data)))
    c = cksum(pseudo + hdr + data)
    hdr = hdr[:16] + struct.pack("!H", c) + hdr[18:]
    return hdr + data


class Peer:
    def __init__(self, send, mode):
        self.send = send
        self.mode = mode
        self.isn = 1000
        self.snd_nxt = self.isn
        self.snd_una = self.isn
        self.win = 8192
        self.cport = 0
        self.state = "listen"
        self.data = b""
        self.fin_seq = None
        self.fin_sent = False
        self.last_send = 0
        self.progress = time.time()
        self.dropped_syn = False
        self.dropped_data = False

    # ---- frames from the client -------------------------------------
    def on_segment(self, sport, seq, ack, flags, data, log):
        if flags & 4:
            log.append("!! peer reset")
            self.state = "reset"
            return
        if flags & 2:
            if self.mode == "dropsyn" and not self.dropped_syn:
                self.dropped_syn = True
                log.append("!! dropping the first SYN")
                return
            self.cport = sport
            self.snd_nxt = self.isn
            self.snd_una = self.isn
            self.win = 8192
            self.emit(tcp(GW, GUEST, PORT, sport, self.isn, seq + 1, 0x12,
                          65535))
            self.snd_nxt += 1
            self.state = "synack"
            return

        if flags & 0x10:
            if ack > self.snd_una and ack <= self.snd_nxt:
                self.snd_una = ack
                self.progress = time.time()

        if self.state in ("synack", "open") and data:
            self.state = "open"
            self.data += data
            if b"\r\n\r\n" in self.data and not self.fin_sent:
                log.append("request complete (%d bytes)" % len(self.data))
                self.build_response()
                if self.mode == "dropdata" and not self.dropped_data:
                    self.dropped_data = True
                    self.drop_next = True
                    log.append("!! dropping the first response segment")
                self.send_window()

    def emit(self, seg):
        self.send(frame(GUEST_MAC, SERVER_MAC, 0x0800,
                        ip4(GW, GUEST, 6, seg)))

    def set_win(self, win):
        if win > 0:
            self.win = win

    # ---- response body ----------------------------------------------
    def build_response(self):
        n = 60000 if self.mode in ("big", "chunked", "close", "dropmid") \
            else 26
        if self.mode in ("big", "chunked", "close", "dropmid"):
            line = b"<p>0123456789abcdef</p>\n"
            body = (line * (n // len(line) + 1))[:n]
        else:
            body = b"<html><body><h1>Hello from the peer</h1></body></html>"
        self.body = body
        if self.mode == "chunked":
            out = b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n" \
                  b"Transfer-Encoding: chunked\r\n\r\n"
            for i in range(0, len(body), 4096):
                part = body[i:i + 4096]
                out += ("%x\r\n" % len(part)).encode() + part + b"\r\n"
            out += b"0\r\n\r\n"
        elif self.mode == "dropmid":
            out = (b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
                   b"Content-Length: " + str(len(body)).encode() +
                   b"\r\n\r\n" + body)
        elif self.mode == "close":
            out = b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n" + body
        else:
            out = (b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
                   b"Content-Length: " + str(len(body)).encode() +
                   b"\r\n\r\n" + body)
        self.out = out
        self.sent = 0
        self.inflight = 0
        self.fin_seq = self.isn + 1 + len(out)
        self.drop_next = False

    def send_window(self):
        if not getattr(self, "out", None):
            return
        if self.state != "open":
            return
        # usable window, in sequence space
        usable = self.snd_una + self.win - self.snd_nxt
        while usable > 0 and self.sent < len(self.out):
            chunk = min(MSS, usable, len(self.out) - self.sent)
            if self.mode == "dropmid" and not self.dropped_data and \
                    self.sent >= 4800:
                self.dropped_data = True
                self.drop_next = True
            if self.drop_next:
                # Count the segment as sent but never put it on the wire: it
                # stays unacknowledged and tick() resends it from snd_una.
                self.drop_next = False
                self.snd_nxt += chunk
                self.sent += chunk
                usable -= chunk
                continue
            part = self.out[self.sent:self.sent + chunk]
            self.emit(tcp(GW, GUEST, PORT, self.cport, self.snd_nxt,
                          self.ack_of, 0x18, 65535, part))
            self.snd_nxt += chunk
            self.sent += chunk
            usable -= chunk
        if self.sent >= len(self.out) and not self.fin_sent:
            if self.snd_nxt == self.fin_seq:
                self.emit(tcp(GW, GUEST, PORT, self.cport, self.fin_seq,
                              self.ack_of, 0x11, 65535))
                self.snd_nxt += 1
                self.fin_sent = True
                self.progress = time.time()

    def tick(self, now):
        if self.state != "open" or not getattr(self, "out", None):
            return
        # Nothing acknowledged for 400 ms: resend from snd_una.
        if self.snd_una < self.snd_nxt and now - self.progress > 0.4:
            off = self.snd_una - (self.isn + 1)
            if self.fin_sent and self.snd_una >= self.fin_seq:
                return
            if off < len(self.out):
                chunk = min(MSS, len(self.out) - off)
                self.emit(tcp(GW, GUEST, PORT, self.cport, self.snd_una,
                              self.ack_of, 0x18, 65535,
                              self.out[off:off + chunk]))
                self.snd_nxt = self.snd_una + chunk
                self.sent = off + chunk
            self.progress = now
        self.send_window()


DNS_MAP = {"a.test": "10.9.9.10", "b.test": "10.9.9.11"}
DNS_FALLBACK = "10.9.9.99"


def dns_reply(query, ip):
    """Echo the question and add one A record."""
    i = 12
    while i < len(query) and query[i]:
        i += 1 + query[i]
    i += 1
    qend = i + 4
    question = query[12:qend]
    hdr = query[:2] + struct.pack("!HHHHH", 0x8180, 1, 1, 0, 0)
    ans = b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 60, 4) + ip2b(ip)
    return hdr + question + ans


def qname(query):
    i = 12
    labels = []
    while i < len(query) and query[i]:
        n = query[i]
        labels.append(query[i + 1:i + 1 + n].decode("latin-1"))
        i += 1 + n
    return ".".join(labels)


def run_dns(mode):
    """Resolve two names over the wire and check each got its own address.

    This is a regression test for a resolver that kept the previous lookup's
    "answered" flag: the second name then returned the first name's address
    without sending a query, so every site after the first opened the wrong
    server (Google answered 404 for everything).
    """
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(os.path.dirname(here))
    exe = os.path.join(root, "build", "tcpharness")

    p = subprocess.Popen(
        [exe, "dns", GUEST, "255.255.255.0", GW, "52:54:00:aa:bb:02",
         "a.test", "b.test"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        bufsize=0)
    os.set_blocking(p.stdout.fileno(), False)
    os.set_blocking(p.stderr.fileno(), False)

    def send(fb):
        p.stdin.write(fb.hex().encode() + b"\n")
        p.stdin.flush()

    buf = b""
    err = b""
    queries = []
    deadline = time.time() + 15
    while time.time() < deadline and p.poll() is None:
        r, _, _ = select.select([p.stdout, p.stderr], [], [], 0.01)
        for f in r:
            chunk = f.read()
            if not chunk:
                continue
            if f is p.stdout:
                buf += chunk
            else:
                err += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            if not line:
                continue
            fb = bytes.fromhex(line.decode())
            if len(fb) < 14:
                continue
            etype = struct.unpack("!H", fb[12:14])[0]
            pkt = fb[14:]
            if etype == 0x0806:
                if struct.unpack("!H", pkt[6:8])[0] == 1:
                    spa = pkt[14:18]
                    arp = (struct.pack("!HHBBH", 1, 0x0800, 6, 4, 2) +
                           SERVER_MAC + ip2b(GW) + GUEST_MAC + spa)
                    send(frame(GUEST_MAC, SERVER_MAC, 0x0806, arp))
                continue
            if etype != 0x0800 or pkt[9] != 17:
                continue
            ihl = (pkt[0] & 15) * 4
            total = struct.unpack("!H", pkt[2:4])[0]
            sport, dport = struct.unpack("!HH", pkt[ihl:ihl + 4])
            if dport != 53:
                continue
            query = pkt[ihl + 8:total]
            name = qname(query)
            queries.append(name)
            answer = dns_reply(query, DNS_MAP.get(name, DNS_FALLBACK))
            udp = struct.pack("!HHHH", 53, sport, 8 + len(answer), 0) + answer
            # Reply from the address that was asked, so the resolver sees a
            # normal answer whether it queried Cloudflare or the gateway.
            send(frame(GUEST_MAC, SERVER_MAC, 0x0800,
                       ip4(".".join(str(x) for x in pkt[16:20]), GUEST, 17,
                           udp)))
        if p.poll() is not None:
            break

    time.sleep(0.05)
    try:
        err += p.stderr.read()
    except Exception:
        pass
    try:
        p.kill()
    except Exception:
        pass

    got = {}
    for line in err.decode("latin-1", "replace").splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[0] == "dns":
            got[parts[1]] = parts[2]
        else:
            print(line)

    failures = 0
    for name, want in DNS_MAP.items():
        have = got.get(name, "none")
        ok = have == want
        print("%s %-8s want %s got %s" % ("ok  " if ok else "FAIL", name,
                                          want, have))
        if not ok:
            failures += 1
    if len(queries) != 2:
        print("FAIL sent %d queries, expected 2" % len(queries))
        failures += 1
    if failures:
        print("dns: %d problem(s)" % failures)
        return 1
    return 0


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "normal"
    if mode == "dns":
        sys.exit(run_dns(mode))
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(os.path.dirname(here))
    exe = os.path.join(root, "build", "tcpharness")
    if not os.path.exists(exe):
        sys.exit("build/tcpharness is missing; run tools/hosttest/tcp.sh")

    p = subprocess.Popen(
        [exe, GUEST, "255.255.255.0", GW, "52:54:00:aa:bb:02", GW,
         str(PORT), "/index.html"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        bufsize=0)
    os.set_blocking(p.stdout.fileno(), False)
    os.set_blocking(p.stderr.fileno(), False)

    def send(fb):
        p.stdin.write(fb.hex().encode() + b"\n")
        p.stdin.flush()

    peer = Peer(send, mode)
    peer.ack_of = 1
    buf = b""
    log = []
    failures = 0
    deadline = time.time() + 40
    harness_out = b""

    while time.time() < deadline:
        r, _, _ = select.select([p.stdout], [], [], 0.01)
        if r:
            chunk = p.stdout.read()
            if chunk:
                buf += chunk
        err = p.stderr.read()
        if err:
            harness_out += err
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            if not line:
                continue
            fb = bytes.fromhex(line.decode())
            if len(fb) < 14:
                continue
            etype = struct.unpack("!H", fb[12:14])[0]
            pkt = fb[14:]
            if etype == 0x0806:
                if struct.unpack("!H", pkt[6:8])[0] == 1:
                    spa = pkt[14:18]
                    arp = (struct.pack("!HHBBH", 1, 0x0800, 6, 4, 2) +
                           SERVER_MAC + ip2b(GW) + GUEST_MAC + spa)
                    send(frame(GUEST_MAC, SERVER_MAC, 0x0806, arp))
                continue
            if etype != 0x0800:
                continue
            ihl = (pkt[0] & 15) * 4
            total = struct.unpack("!H", pkt[2:4])[0]
            src = ".".join(str(x) for x in pkt[12:16])
            dst = ".".join(str(x) for x in pkt[16:20])
            ipok = cksum(pkt[:ihl]) == 0
            if pkt[9] != 6:
                continue
            seg = pkt[ihl:total]
            sport, dport, seq, ack, _, flags, win, _, _ = struct.unpack(
                "!HHIIBBHHH", seg[:20])
            data = seg[20:]
            pseudo = (ip2b(src) + ip2b(dst) +
                      struct.pack("!BBH", 0, 6, len(seg)))
            tcpok = cksum(pseudo + seg) == 0
            names = [n for b, n in ((2, "SYN"), (16, "ACK"), (1, "FIN"),
                                    (4, "RST")) if flags & b]
            if not (ipok and tcpok):
                failures += 1
            if mode in ("normal", "dropsyn", "dropdata"):
                log.append("%s:%d -> %d [%s] seq=%d ack=%d len=%d win=%d "
                           "ipck=%s tcpck=%s" %
                           (src, sport, dport, "|".join(names), seq, ack,
                            len(data), win, "ok" if ipok else "BAD",
                            "ok" if tcpok else "BAD"))
            peer.ack_of = seq + len(data) + (1 if flags & 2 else 0)
            if flags & 0x10 and ack > peer.snd_una:
                peer.snd_una = ack
                peer.progress = time.time()
            if win > 0 and flags & 0x10:
                peer.win = win
            peer.on_segment(sport, seq, ack, flags, data, log)

        peer.tick(time.time())

        if p.poll() is not None:
            break

    time.sleep(0.05)
    try:
        harness_out += p.stderr.read()
    except Exception:
        pass
    try:
        p.kill()
    except Exception:
        pass
    for line in log:
        print(line)
    text = harness_out.decode(errors="replace")
    for line in text.splitlines():
        if line.startswith("harness:"):
            print(line)
    # The harness writes the body straight after its status line.
    print("checksum failures: %d" % failures)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
