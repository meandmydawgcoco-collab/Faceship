#!/usr/bin/env python3
"""
dev_run.py - developer helper: runs the game for a few seconds and reports
where it is. If it is still running when time is up, it pauses it with a
debugger (gdb) and prints which game functions it is inside, by name.

Usage: python tools/dev_run.py <galaxy2 program> <main.dol> [seconds]
"""
import os, re, subprocess, sys, time, signal

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

def load_names():
    names = {}
    rx = re.compile(r"^(\S+) = \.(?:init|text):0x([0-9A-Fa-f]+); // type:(?:function|label)")
    for line in open(os.path.join(ROOT, "config", "SB4E01", "symbols.txt"), encoding="utf-8"):
        m = rx.match(line)
        if m: names.setdefault(m.group(2).upper(), m.group(1))
    return names

def main():
    exe, dol = sys.argv[1], sys.argv[2]
    secs = float(sys.argv[3]) if len(sys.argv) > 3 else 8
    env = dict(os.environ)
    log = open("/tmp/g2_run.log", "w")
    p = subprocess.Popen([exe, dol], stdout=log, stderr=subprocess.STDOUT, env=env)
    t0 = time.time()
    while time.time() - t0 < secs and p.poll() is None:
        time.sleep(0.2)
    status = "exited with code %s" % p.returncode if p.poll() is not None else "still running"
    bt = ""
    if p.poll() is None:
        r = subprocess.run(["gdb", "-q", "-batch", "-p", str(p.pid), "-ex", "thread apply all bt 25"],
                           capture_output=True, text=True, timeout=60)
        bt = r.stdout
        p.send_signal(signal.SIGKILL); p.wait()
    log.close()
    out = open("/tmp/g2_run.log", errors="replace").read()
    print("=== program %s after %.1fs ===" % (status, time.time() - t0))
    lines = out.splitlines()
    print("\n".join(lines[:40] + (["... (%d more lines)" % (len(lines) - 80)] if len(lines) > 80 else []) + (lines[-40:] if len(lines) > 80 else lines[40:])))
    if bt:
        names = load_names()
        print("=== where it is ===")
        for line in bt.splitlines():
            m = re.search(r"f_([0-9A-F]{8})", line)
            if m: print("  %s  %s" % (m.group(1), names.get(m.group(1), "?")))
            elif re.search(r"in (\w+)", line) and line.startswith("#"):
                print("  " + re.search(r"in ([\w:~<>]+)", line).group(1))

if __name__ == "__main__":
    main()
