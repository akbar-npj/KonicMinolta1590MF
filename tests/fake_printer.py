#!/usr/bin/env python3
"""Fake pagepro 1590MF print server for the USTATUS backend tests.

Speaks just enough of the 9100 protocol: it accepts a job, answers
@PJL INFO STATUS, and pushes the status blocks the backend has to parse.

  python3 fake_printer.py --port 19100 [--jam]

Sequence on a connection:
  Sleep -> (job data arrives) -> Printing -> Paper Jam -> Sleep
"""
import argparse
import socket
import sys
import time


def block(code, display, online=True):
    return (
        b"@PJL USTATUS DEVICE\r\n"
        b"CODE=" + code + b"\r\n"
        b'DISPLAY="' + display + b'"\r\n'
        b"ONLINE=" + (b"TRUE" if online else b"FALSE") + b"\r\n\x0c"
    )


SLEEP = block(b"40000", b"Sleep")
PRINTING = block(b"40010", b"Printing")
JAM = block(b"40021", b"Paper Jam")
READY = block(b"40002", b"Ready")


def safe_send(conn, data):
    try:
        conn.sendall(data)
        return True
    except OSError:
        return False


def serve(port, with_jam, verbose):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(4)
    if verbose:
        print(f"fake printer listening on 127.0.0.1:{port}", file=sys.stderr)

    while True:
        conn, addr = srv.accept()
        conn.settimeout(0.2)
        if verbose:
            print(f"connection from {addr}", file=sys.stderr)

        # Unsolicited initial state, like the real engine after USTATUS=ON.
        if not safe_send(conn, SLEEP):
            conn.close()
            continue

        got_data = False
        sent_printing = False
        deadline = time.time() + 10

        while time.time() < deadline:
            try:
                data = conn.recv(65536)
            except socket.timeout:
                data = b""

            if data:
                got_data = True
                if not sent_printing:
                    if not safe_send(conn, PRINTING):
                        break
                    sent_printing = True
                if with_jam and b"\f" in data:
                    safe_send(conn, JAM)
            else:
                if got_data:
                    break

        if with_jam:
            # Jam cleared once the job is over.
            safe_send(conn, READY)
        safe_send(conn, SLEEP)
        # Real engines keep the channel open after the last block; holding it
        # briefly also lets the backend's grace window see the final status.
        time.sleep(1.0)
        try:
            conn.shutdown(socket.SHUT_WR)
        except OSError:
            pass
        conn.close()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=19100)
    ap.add_argument("--jam", action="store_true")
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    try:
        serve(a.port, a.jam, a.verbose)
    except KeyboardInterrupt:
        pass
