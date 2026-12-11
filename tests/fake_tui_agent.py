"""A hook-less TUI agent, for the daemon's fallback state detection.

Copied into a temp dir under a known agent's name (e.g. "goose") and run as
`python3 <dir>/goose`, so the daemon finds a known agent in the pane's
foreground. It never calls lmux: it only behaves like an agent does.

    1. "thinks": redraws a spinner for --busy seconds     -> working
    2. prints an OSC 9 notification and waits for a line  -> blocked
    3. works again after the reply                        -> working
    4. sits at its prompt for --quiet seconds             -> idle
    5. exits 0                                            -> done
"""
import sys
import time


def arg(name, default):
    return float(sys.argv[sys.argv.index(name) + 1]) if name in sys.argv else default


def spin(seconds):
    end = time.time() + seconds
    frames = "|/-\\"
    i = 0
    while time.time() < end:
        sys.stdout.write(f"\r{frames[i % 4]} thinking...")
        sys.stdout.flush()
        i += 1
        time.sleep(0.05)
    sys.stdout.write("\r\n")
    sys.stdout.flush()


busy = arg("--busy", 1.5)
spin(busy)
sys.stdout.write("\x1b]9;goose: approve running `make test`?\x07Approve? [y/n] ")
sys.stdout.flush()
sys.stdin.readline()
spin(busy)
sys.stdout.write("done> ")
sys.stdout.flush()
time.sleep(arg("--quiet", 3.0))
sys.exit(0)
