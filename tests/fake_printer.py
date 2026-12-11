#!/usr/bin/env python3
"""Fake pagepro 1590MF print server for the USTATUS backend tests.

Speaks just enough of the 9100 protocol: it accepts a job, answers
@PJL INFO STATUS, and pushes the status blocks the backend has to parse.

  python3 fake_printer.py --port 19100 [--jam]

Sequence on a connection:
  Sleep -> (job data arrives) -> Printing -> Paper Jam -> Sleep
"""
import argparse
import os
import socket
import sys
import time


def log_control(line):
    path = os.environ.get("FAKE_LOG")
    if path:
        with open(path, "a", encoding="utf-8") as fh:
            fh.write(line + "\n")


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

# Answers to the queries the backend sends when it closes the job.
INFO_USTATUS_OFF = (
    b"@PJL INFO USTATUS\r\n"
    b"DEVICE=OFF [3 ENUMERATED]\r\n\tOFF\r\n\tON\r\n\tVERBOSE\r\n"
    b"JOB=OFF [2 ENUMERATED]\r\n\tOFF\r\n\tON\r\n\x0c"
)
POWERSAVE_ON = b"@PJL DINQUIRE POWERSAVE\r\nON\r\n\x0c"
POWERSAVE_OFF = b"@PJL DINQUIRE POWERSAVE\r\nOFF\r\n\x0c"


def safe_send(conn, data):
    try:
        conn.sendall(data)
        return True
    except OSError:
        return False


def serve(port, with_jam, sticky_jam, verbose, powersave_off=False):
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
                continue

            if not data:
                break

            # The backend switches USTATUS off on its own connection when the
            # job is over, and confirms it took by asking INFO USTATUS back.
            # Answer that, and the power-save question, before hanging up.
            if b"USTATUS DEVICE=OFF" in data or b"USTATUS JOB=OFF" in data:
                log_control("USTATUSOFF")
                # Answer in the order the backend asked, like the engine does.
                if b"DINQUIRE POWERSAVE" in data:
                    safe_send(conn, POWERSAVE_OFF if powersave_off else POWERSAVE_ON)
                if b"INFO USTATUS" in data:
                    safe_send(conn, INFO_USTATUS_OFF)
                break

            # A status query is not a job: the engine answers it without
            # entering the printing state.
            if b"INFO STATUS" in data:
                continue

            got_data = True
            if not sent_printing:
                if not safe_send(conn, PRINTING):
                    break
                sent_printing = True
            if with_jam and b"\f" in data:
                safe_send(conn, JAM)

        if with_jam and not sticky_jam:
            # Jam cleared once the job is over.
            safe_send(conn, READY)
        if not sticky_jam:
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
    ap.add_argument("--jam-sticky", action="store_true",
                    help="jam never clears; the last block is still the error")
    ap.add_argument("--powersave-off", action="store_true",
                    help="report POWERSAVE=OFF like a printer that will not sleep")
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    try:
        serve(a.port, a.jam, a.jam_sticky, a.verbose, a.powersave_off)
    except KeyboardInterrupt:
        pass
