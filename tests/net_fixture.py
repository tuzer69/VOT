#!/usr/bin/env python3
"""Локальные HTTP- и SOCKS5-серверы для проверки сетевого слоя (тест network_transport_*).

Запуск: python3 net_fixture.py   — печатает значения VOT_TEST_HTTP и VOT_TEST_SOCKS и работает до остановки.
SOCKS5-сервер требует логин user и пароль p@ss, а имя fixture.invalid сам направляет на HTTP-сервер:
так проверяется, что имя разрешает прокси, а не клиент.
"""
import socket, socketserver, struct, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Http(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, body=b"", headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/hello":
            self.reply(200, b"hello " + self.headers.get("Authorization", "").encode())
        elif self.path == "/big":
            self.reply(200, b"x" * 200000)
        elif self.path == "/slow":
            time.sleep(4)
            self.reply(200, b"late")
        elif self.path == "/limited":
            self.reply(429, b"{}", [("Retry-After", "45")])
        else:
            self.reply(404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        self.reply(200, self.headers.get("Content-Type", "").encode() + b"|" + body)


class Socks(socketserver.BaseRequestHandler):
    def handle(self):
        s = self.request
        version, count = s.recv(2)
        methods = s.recv(count)
        if 2 not in methods:
            s.sendall(b"\x05\xff")
            return
        s.sendall(b"\x05\x02")
        _, ulen = s.recv(2)
        user = s.recv(ulen)
        plen = s.recv(1)[0]
        password = s.recv(plen)
        if (user, password) != (b"user", b"p@ss"):
            s.sendall(b"\x01\x01")
            return
        s.sendall(b"\x01\x00")
        _, command, _, kind = s.recv(4)
        if kind == 3:
            host = s.recv(s.recv(1)[0]).decode()
        elif kind == 1:
            host = socket.inet_ntoa(s.recv(4))
        else:
            s.sendall(b"\x05\x08\x00\x01" + bytes(6))
            return
        port = struct.unpack("!H", s.recv(2))[0]
        if host == "fixture.invalid":
            host = "127.0.0.1"
        elif kind == 3:
            s.sendall(b"\x05\x04\x00\x01" + bytes(6))
            return
        upstream = socket.create_connection((host, port))
        s.sendall(b"\x05\x00\x00\x01" + bytes(6))

        def pump(a, b):
            try:
                while data := a.recv(65536):
                    b.sendall(data)
            except OSError:
                pass
            finally:
                for x in (a, b):
                    try:
                        x.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass

        threading.Thread(target=pump, args=(upstream, s), daemon=True).start()
        pump(s, upstream)


class ThreadedSocks(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


if __name__ == "__main__":
    http = ThreadingHTTPServer(("127.0.0.1", 0), Http)
    socks = ThreadedSocks(("127.0.0.1", 0), Socks)
    threading.Thread(target=http.serve_forever, daemon=True).start()
    threading.Thread(target=socks.serve_forever, daemon=True).start()
    print(f"VOT_TEST_HTTP=http://127.0.0.1:{http.server_address[1]}")
    print(f"VOT_TEST_SOCKS=socks5://user:p%40ss@127.0.0.1:{socks.server_address[1]}", flush=True)
    threading.Event().wait()
