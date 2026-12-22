#!/usr/bin/env python3
"""What more CPUs would give a workload under the big kernel lock, and what a perfect split of parts of it would add.

    bkl_model.py SEGS [--cpus 1,2,4] [--free NAME=site+site...]... [--drop site+site]

SEGS is the segs= file of tools/bench/prof/bklprof.c from a run at one CPU: one line per hold of the lock, in instructions. The model gives
the holds to N CPUs in trace order: a CPU runs the user code before the hold in parallel with the others, waits for the lock in arrival
order, and holds it. The command's own first thread (and the marker program) runs alone, the other tasks run on all CPUs: dependences
between them are not known, so the times are lower bounds. Time is instructions: every instruction costs the same, no cache misses.
--free: a variant in which the holds of these sites need no lock (`all`: every site), so the gain of a perfect split. --drop: sites left
out altogether; the default drops the clock interrupt and the test init's poll loop, whose number depends on the guest clock (64 ns per
instruction under the test kit's -icount), not on the work. Also printed: the bound max(serial, work / N) (Amdahl) for each."""
import argparse
import heapq


def simulate(segs, main, n, free):
    serial = sum(b + h for t, b, _, h in segs if t in main)
    work = [(b, h, "all" in free or s in free) for t, b, s, h in segs if t not in main]
    par, held = sum(b + h for b, h, _ in work), sum(h for _, h, f in work if not f)
    end = lock_at = at = 0
    arrivals = []                               # (when the CPU asks for the lock, tie, hold, needs no lock)
    for b, h, f in work[:n]:
        heapq.heappush(arrivals, (b, at, h, f))
        at += 1
    while arrivals:                             # always the earliest request next: the lock is a ticket lock
        t, _, h, f = heapq.heappop(arrivals)
        if f:
            t += h
        else:
            t = lock_at = max(t, lock_at) + h
        end = max(end, t)
        if at < len(work):
            b, h, f = work[at]
            heapq.heappush(arrivals, (t + b, at, h, f))
            at += 1
    return serial + end, serial + max(held, par / n), serial, par, held


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("segs")
    ap.add_argument("--cpus", default="1,2,4")
    ap.add_argument("--free", action="append", default=[], help="NAME=site+site")
    ap.add_argument("--drop", default="timer_interrupt+sc_nanosleep+sc_wait4+isr7")
    a = ap.parse_args()
    drop, segs, order = set(a.drop.split("+")), [], []
    with open(a.segs) as f:
        for line in f:
            task, user, opened, site, hold = line.split()
            if int(task) not in order:
                order.append(int(task))
            segs.append((int(task), int(user) + int(opened), site, 0 if site in drop else int(hold)))
    lone = set(order[:2])
    variants = [("lock as it is", set())] + [(v.split("=")[0], set(v.split("=")[1].split("+"))) for v in a.free]
    base = simulate(segs, lone, 1, set())[0]
    print("%s: %.1fM instructions, first thread %.1fM, others %.1fM of which held %.1fM" % (
        (a.segs, base / 1e6) + tuple(x / 1e6 for x in simulate(segs, lone, 1, set())[2:5])))
    for name, free in variants:
        row = []
        for n in map(int, a.cpus.split(",")):
            t, bound = simulate(segs, lone, n, free)[:2]
            row.append("%d CPUs %6.1fM x%.2f (bound x%.2f)" % (n, t / 1e6, base / t, base / bound))
        print("  %-28s %s" % (name, "   ".join(row)))


if __name__ == "__main__":
    main()
