#!/usr/bin/env python3
"""Boot xv6 under QEMU, run `mmapcheck [args]`, print the output, stop QEMU.

  ./run_mmapcheck.py            run every automatic test
  ./run_mmapcheck.py 12         run only test T12
  ./run_mmapcheck.py exec       run the exec-while-mapped test
Exit code: 0 = all CORE tests passed, 1 = a CORE test failed, 2 = hang/panic.
"""
import os, select, signal, subprocess, sys, time

args = " ".join(sys.argv[1:])
TIMEOUT = 600

subprocess.run(["make", "fs.img", "kernel/kernel"], check=True,
               stdout=subprocess.DEVNULL)
p = subprocess.Popen(["make", "qemu"], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                     start_new_session=True)
buf, sent, start, code = "", False, time.time(), 2
try:
    while time.time() - start < TIMEOUT:
        r, _, _ = select.select([p.stdout], [], [], 1.0)
        if r:
            d = os.read(p.stdout.fileno(), 4096)
            if not d:
                break
            t = d.decode(errors="replace")
            sys.stdout.write(t); sys.stdout.flush()
            buf += t
        if not sent and buf.rstrip().endswith("$"):
            p.stdin.write(("mmapcheck %s\n" % args).encode()); p.stdin.flush()
            sent = True; buf = ""
        if "panic:" in buf:
            time.sleep(1)
            print("\n*** KERNEL PANIC detected -> test run aborted ***")
            break
        if "MMAPCHECK DONE" in buf and "stretch_fail=" in buf:
            time.sleep(0.5)
            code = 0 if "core_fail=0" in buf else 1
            break
        if sent and "exec-with-live-mapping: ok" in buf:
            print("\n*** exec test passed ***"); code = 0; break
    else:
        print("\n*** TIMEOUT (kernel hang?) ***")
finally:
    try: os.killpg(p.pid, signal.SIGKILL)
    except Exception: pass
sys.exit(code)
