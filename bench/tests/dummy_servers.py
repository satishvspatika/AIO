"""Dummy record servers for test_server1.sh: one port for each behaviour. Every request body goes to <dir>/<name>.log.
   python3 dummy_servers.py <dir> <first port>"""
import socketserver, sys, threading
D, P = sys.argv[1], int(sys.argv[2])
KINDS = ["old", "good", "json", "page", "blank", "missing", "reject", "close", "flaky"]   # P, P+1, ...
count = {}
def answer(kind, n):
    page = "<html><body>Recharge your SIM</body></html>"
    return {"old": (200, "Success"), "good": (200, "Success"), "json": (200, '{"status":"success","Message":"Successfully inserted"}'),
            "page": (200, page), "blank": (200, "OK"), "missing": (404, page), "reject": (200, "Rejected"), "close": None,
            "flaky": (200, "Success") if n % 3 == 0 else None}[kind]
class H(socketserver.StreamRequestHandler):
    timeout = 5
    def handle(self):
        kind, length, first = self.server.kind, 0, self.rfile.readline().decode()
        while (l := self.rfile.readline().strip()):
            if l.lower().startswith(b"content-length:"): length = int(l.split(b":")[1])
        body = self.rfile.read(length).decode()
        count[kind] = count.get(kind, 0) + 1
        a = answer(kind, count[kind])
        with open(f"{D}/{kind}.log", "a") as f: f.write(f"{'took' if a and 'uccess' in a[1] else 'no  '} {first.split()[1]} {body}\n")
        if a: self.wfile.write(f"HTTP/1.1 {a[0]} X\r\nDate: Thu, 17 Dec 2026 06:00:00 GMT\r\nContent-Length: {len(a[1])}\r\nConnection: close\r\n\r\n{a[1]}".encode())
class S(socketserver.ThreadingTCPServer):
    allow_reuse_address = daemon_threads = True
for i, k in enumerate(KINDS):
    s = S(("127.0.0.1", P + i), H); s.kind = k
    threading.Thread(target=s.serve_forever).start()
