#!/usr/bin/env python3
"""Static list of the kernel's global data and how each is touched: with interrupts off, or possibly on.

  irqstate.py KERNEL.bin [--src src/CoalOS] [--json OUT.json] [--csv OUT.csv] [--only SYMBOL]

Reads the object code (objdump -d of the release kernel: what really runs, inlines and macros expanded) and nothing else
but the symbol table. For every data symbol (.data, .bss) it lists the instructions that read it, write it or take its
address, and for each of those whether interrupts can be on there. The kernel is preemptible exactly where they are on
(a clock event calls schedule()), so a global that is written with interrupts possibly on, and touched by more than one
task or by an interrupt handler, needs another protection (a mutex, a single owner) or it is a race.

How the interrupt state is known: a data-flow over each function. `cli` turns them off, `sti` on, `popf` restores what
the function was entered with (the kernel only pops flags it saved with pushf: local_irq_restore), a call of
spinlock_acquire_irqsave turns them off and spinlock_release_irqrestore restores. Where two paths meet, the state that
is "more on" wins. What a function is entered with comes from its callers, to a fixed point: a function is entered
with interrupts possibly on if some caller calls it in that state, or if its address is taken (system calls, file
operations: called through a pointer) and it is not a known interrupt-time callback. This over-reports (a function only
ever reached through a pointer from an interrupt handler counts as "on"), and never calls an access safe that is not,
within what objdump shows: accesses through a pointer that was computed elsewhere (address taken) are not seen at all;
the table marks those symbols, and the dynamic checker (racecheck) covers them.

Classes printed per symbol:
  init-only    written only by code that runs before the first task (reachable from kernel_main_init and nothing else)
  irq-off      every access outside init runs with interrupts off
  read-on      written with interrupts off only, but read with interrupts possibly on
  WRITE-ON     written with interrupts possibly on                      <- the ones to check by hand
  atomic       written with interrupts possibly on, but only by locked instructions (lock xadd, xchg ...)
  +addr        its address is taken somewhere: more accesses exist than are listed
  +irq         some access is in code reachable from an interrupt handler
  +mutex       some interrupts-on access is made between mutex_lock and mutex_unlock of the same function
"""
import argparse
import bisect
import collections
import csv
import json
import re
import subprocess
import sys

OFF, ENTRY, ON = 0, 1, 2
INSN = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
FUNC = re.compile(r"^([0-9a-f]+) <([^>]+)>:$")
HEXADDR = re.compile(r"(?<![\w$])(-?0x[0-9a-f]+)\(|(?<![\w$%(])(0x[0-9a-f]{8,16})(?![\w(])|\$(0x[0-9a-f]{8,16})\b|# ([0-9a-f]{8,16}) <")
TARGET = re.compile(r"^([0-9a-f]+) <([^>+]+)(\+0x[0-9a-f]+)?>")
# Mnemonics that do not write their destination operand (AT&T: the last one).
NO_WRITE = ("cmp", "test", "push", "bt", "ucomis", "comis", "jmp", "call", "nop", "prefetch")
RMW_ONE = ("inc", "dec", "neg", "not", "shl", "shr", "sar", "sal", "rol", "ror", "pop", "set")
IRQ_OFF_CALLS = {"spinlock_acquire_irqsave"}
IRQ_RESTORE_CALLS = {"spinlock_release_irqrestore"}
# Called through a pointer, but only from interrupt handlers or with interrupts off (kernel/cpu/idt.c, timer callbacks).
IRQ_CALLBACK_HINTS = ("_irq", "_isr", "_interrupt", "irq_handler", "_expired", "device_not_available")


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout


class Kernel:
    def __init__(self, path):
        self.path = path
        self.funcs = {}          # name@addr -> list of (addr, mnem, ops)
        self.func_at = {}        # start addr -> key
        self.data = []           # (addr, size, kind, name, where)
        self._symbols()
        self._disassemble()

    def _symbols(self):
        lines = run(["nm", "-n", "-S", "-l", self.path]).splitlines()
        self.fsyms = []
        for line in lines:
            f = line.split("\t")
            where = f[1] if len(f) > 1 else ""
            g = f[0].split()
            if len(g) == 4:
                addr, size, kind, name = int(g[0], 16), int(g[1], 16), g[2], g[3]
            elif len(g) == 3:
                addr, size, kind, name = int(g[0], 16), 0, g[1], g[2]
            else:
                continue
            i = where.find("/kernel/")
            where = where[i + 1:] if i >= 0 else where
            if kind in "bBdD" and size:
                self.data.append((addr, size, kind, name, where))
            elif kind in "tT":
                self.fsyms.append((addr, name))
        self.data.sort()
        self.daddrs = [d[0] for d in self.data]

    def data_at(self, addr):
        i = bisect.bisect_right(self.daddrs, addr) - 1
        if i >= 0 and addr < self.data[i][0] + self.data[i][1]:
            return i
        return None

    def _disassemble(self):
        cur = None
        for line in run(["objdump", "-d", "--no-show-raw-insn", self.path]).splitlines():
            m = FUNC.match(line)
            if m:
                cur = "%s@%s" % (m.group(2), m.group(1).lstrip("0"))
                self.funcs[cur] = []
                self.func_at[int(m.group(1), 16)] = cur
                continue
            m = INSN.match(line)
            if m and cur:
                self.funcs[cur].append((int(m.group(1), 16), m.group(2), m.group(3)))


def name_of(key):
    return key.split("@")[0]


def data_refs(k, mnem, ops):
    """[(data index, 'r'|'w'|'rw'|'a')] for one instruction."""
    out = []
    if not ops:
        return out
    parts = split_operands(ops.split("#")[0].strip())
    comment = ops.split("#", 1)[1] if "#" in ops else ""
    for pos, op in enumerate(parts):
        addr, how = None, None
        m = re.match(r"^\$(0x[0-9a-f]+)$", op)
        if m:
            addr, how = int(m.group(1), 16), "a"
        elif "(%rip)" in op:
            cm = re.search(r"([0-9a-f]{8,16}) <", comment)
            if cm:
                addr = int(cm.group(1), 16)
        else:
            m = re.match(r"^(?:%\w+:)?(-?0x[0-9a-f]+)(\(.*\))?$", op)
            if m:
                addr = int(m.group(1), 16) & 0xFFFFFFFFFFFFFFFF
                if addr < 0x80000000 and addr >= 0x100000:      # objdump prints the 32-bit displacement unsigned for some forms
                    addr |= 0xFFFFFFFF00000000
        if addr is None:
            continue
        i = k.data_at(addr)
        if i is None:
            continue
        if how is None:
            if mnem.startswith("lea"):
                how = "a"
            elif len(parts) == 1:
                how = "rw" if mnem.startswith(RMW_ONE) else "r" if mnem.startswith(NO_WRITE) or mnem.startswith(("mul", "div", "idiv", "imul")) else "rw"
            elif pos == len(parts) - 1:
                if mnem.startswith(NO_WRITE):
                    how = "r"
                elif mnem.startswith(("mov", "lea", "set", "cmov")) and not mnem.startswith("movs"):
                    how = "w"
                else:
                    how = "rw"          # add, or, and, xchg, cmpxchg, ...: read and write
            else:
                how = "r"
        out.append((i, how))
    return out


def split_operands(s):
    parts, depth, cur = [], 0, ""
    for ch in s:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        parts.append(cur.strip())
    return parts


def no_return(k):
    """Functions that never return (a panic, the end of a task): no `ret`, no indirect jump, and every jump out of the function goes
    to another such function. The code laid out behind a call of one is not reached from it."""
    cand = {}
    for key, insns in k.funcs.items():
        if any(m.startswith(("ret", "iret", "sysret")) for _, m, _ in insns):
            continue
        outs, bad = set(), False
        for _, mnem, ops in insns:
            if not mnem.startswith("j"):
                continue
            tm = TARGET.match(ops)
            if not tm:
                bad = True                  # jmp *%rax
            elif tm.group(3) is None and name_key(k, tm) != key:
                outs.add(name_key(k, tm))
        if not bad:
            cand[key] = outs
    changed = True
    while changed:
        changed = False
        for key in list(cand):
            if any(o not in cand for o in cand[key]):
                del cand[key]
                changed = True
    return set(cand)


def name_key(k, tm):
    return k.func_at.get(int(tm.group(1), 16))


def analyse(k):
    """Per function: state before every instruction (OFF/ENTRY/ON, mutex depth > 0), calls with their state, address-taken functions."""
    info = {}
    taken = set()
    starts = set(k.func_at)
    dead_end = no_return(k)
    for key, insns in k.funcs.items():
        index = {a: n for n, (a, _, _) in enumerate(insns)}
        state = [None] * len(insns)
        mutex = [0] * len(insns)
        calls = []
        work = [(0, ENTRY, 0)] if insns else []
        while work:
            n, st, mx = work.pop()
            while n < len(insns):
                if state[n] is not None and state[n] >= st and mutex[n] <= mx:
                    break
                state[n] = st if state[n] is None else max(state[n], st)
                mutex[n] = mx if state[n] is None else min(mutex[n], mx) if mutex[n] else mx
                st = state[n]
                a, mnem, ops = insns[n]
                tm = TARGET.match(ops) if mnem.startswith(("j", "call")) else None
                if mnem == "cli":
                    st = OFF
                elif mnem == "sti":
                    st = ON
                elif mnem.startswith("popf"):
                    st = ENTRY
                elif mnem.startswith("call"):
                    callee = tm.group(2) if tm and not tm.group(3) else None
                    ckey = k.func_at.get(int(tm.group(1), 16)) if tm and not tm.group(3) else None
                    calls.append((n, ckey, st))
                    if callee in IRQ_OFF_CALLS:
                        st = OFF
                    elif callee in IRQ_RESTORE_CALLS:
                        st = ENTRY
                    elif callee == "mutex_lock":
                        mx += 1
                    elif callee == "mutex_unlock":
                        mx = max(0, mx - 1)
                    if ckey in dead_end:
                        break
                elif mnem.startswith("j"):
                    if tm:
                        t = int(tm.group(1), 16)
                        if t in index:
                            work.append((index[t], st, mx))
                        elif t in k.func_at:                      # tail call
                            calls.append((n, k.func_at[t], st))
                    if mnem == "jmp":
                        break
                elif mnem.startswith(("ret", "iret", "ud2", "hlt")) and mnem != "hlt":
                    break
                # function addresses used as data
                for m in re.finditer(r"\$0x([0-9a-f]{8,16})\b", ops):
                    t = int(m.group(1), 16)
                    if t in starts:
                        taken.add(k.func_at[t])
                if mnem.startswith("lea") and "(%rip)" in ops:
                    cm = re.search(r"# ([0-9a-f]{8,16}) <", ops)
                    if cm and int(cm.group(1), 16) in starts:
                        taken.add(k.func_at[int(cm.group(1), 16)])
                n += 1
        info[key] = (state, mutex, calls)
    # function pointers stored in initialised data (operation tables): every text address found in .data/.rodata words
    return info, taken


def table_pointers(k):
    """Functions whose address sits in a data section (operation tables, the system call table)."""
    out = set()
    dump = run(["objdump", "-s", "-j", ".data", "-j", ".rodata", k.path])
    blob_words = set()
    for line in dump.splitlines():
        f = line.split()
        if len(f) < 2 or not re.match(r"^[0-9a-f]{8,16}$", f[0]):
            continue
        hexs = "".join(x for x in f[1:5] if re.match(r"^[0-9a-f]{8}$", x))
        base = int(f[0], 16)
        raw = bytes.fromhex(hexs)
        for off in range(0, len(raw) - 7, 8):
            if (base + off) % 8 == 0:
                blob_words.add(int.from_bytes(raw[off:off + 8], "little"))
    for a, key in k.func_at.items():
        if a in blob_words:
            out.add(key)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("kernel")
    ap.add_argument("--json")
    ap.add_argument("--csv")
    ap.add_argument("--only")
    ap.add_argument("--irq-roots", default="isr_common_handler,page_fault_c,scheduler_timer_event",
                    help="functions that run in interrupt context; their callees are marked +irq")
    ap.add_argument("--irq-callbacks", default="",
                    help="functions called through a pointer with interrupts off (interrupt handlers, timer callbacks), comma-separated; "
                         "from the source: grep -rhoE '(\\.|->)fn = &?\\w+' and the register_int_handler() calls")
    a = ap.parse_args()
    k = Kernel(a.kernel)
    info, taken = analyse(k)
    taken |= table_pointers(k)
    by_name = collections.defaultdict(list)
    for key in k.funcs:
        by_name[name_of(key)].append(key)

    # Entry states to a fixed point. Functions called through pointers enter with interrupts possibly on, unless their name
    # says interrupt-time callback.
    entry_on = {key: False for key in k.funcs}
    callbacks = set(x for x in a.irq_callbacks.split(",") if x)
    for key in taken:
        if name_of(key) not in callbacks and not any(h in name_of(key) for h in IRQ_CALLBACK_HINTS):
            entry_on[key] = True
    for root in ("syscall_dispatch", "kernel_main_init", "idle_loop"):      # task_start runs with them off until the switch is finished
        for key in by_name.get(root, []):
            entry_on[key] = True
    changed = True
    while changed:
        changed = False
        for key, (state, mutex, calls) in info.items():
            for n, callee, st in calls:
                if callee and not entry_on[callee] and (st == ON or (st == ENTRY and entry_on[key])):
                    entry_on[callee] = True
                    changed = True

    def reach(roots, skip=()):
        seen, todo = set(), [key for r in roots for key in by_name.get(r, [])]
        while todo:
            f = todo.pop()
            if f in seen or name_of(f) in skip:
                continue
            seen.add(f)
            todo += [c for _, c, _ in info[f][2] if c]
        return seen

    irq = reach(a.irq_roots.split(",") + sorted(callbacks))
    init = reach(["kernel_main_init"])
    callers = collections.defaultdict(set)
    for key, (_, _, calls) in info.items():
        for _, c, _ in calls:
            if c:
                callers[c].add(key)
    # init-only: reachable from kernel_main_init, not address-taken, and every caller is init-only too
    init_only = set(f for f in init if f not in taken)
    changed = True
    while changed:
        changed = False
        for f in list(init_only):
            if name_of(f) == "kernel_main_init":
                continue
            if not callers[f] or any(c not in init_only for c in callers[f]):
                init_only.discard(f)
                changed = True

    acc = collections.defaultdict(list)        # data index -> (func key, how, on, mutex, addr)
    for key, insns in k.funcs.items():
        state, mutex, _ = info[key]
        for n, (addr, mnem, ops) in enumerate(insns):
            if state[n] is None:
                continue
            atomic = mnem == "lock" or mnem.startswith("xchg")          # one instruction that other CPUs and interrupts see whole
            if mnem == "lock":
                mnem, _, ops = ops.partition(" ")
                ops = ops.strip()
            for i, how in data_refs(k, mnem, ops):
                on = state[n] == ON or (state[n] == ENTRY and entry_on[key])
                acc[i].append((key, "x" if atomic and "w" in how else how, on, mutex[n] > 0, addr))

    rows = []
    for i, (addr, size, kind, name, where) in enumerate(k.data):
        if a.only and name != a.only:
            continue
        sites = acc.get(i, [])
        live = [s for s in sites if s[0] not in init_only]
        w_on = sorted(set(name_of(s[0]) for s in live if "w" in s[1] and s[2]))
        w_off = sorted(set(name_of(s[0]) for s in live if "w" in s[1] and not s[2]))
        r_on = sorted(set(name_of(s[0]) for s in live if s[1] == "r" and s[2]))
        r_off = sorted(set(name_of(s[0]) for s in live if s[1] == "r" and not s[2]))
        addr_taken = sorted(set(name_of(s[0]) for s in sites if s[1] == "a"))
        w_init = sorted(set(name_of(s[0]) for s in sites if "w" in s[1] and s[0] in init_only))
        x_on = sorted(set(name_of(s[0]) for s in live if s[1] == "x" and s[2]))
        if w_on:
            cls = "WRITE-ON"
        elif x_on:
            cls = "atomic"
        elif r_on and (w_off or w_init):
            cls = "read-on"
        elif not w_on and not w_off and not r_on and not r_off:
            cls = "init-only" if sites else "unreferenced"
        elif not w_on and not w_off:
            cls = "init-only" if not r_on else "read-on"
        else:
            cls = "irq-off"
        flags = []
        if addr_taken:
            flags.append("+addr")
        if any(s[0] in irq for s in live):
            flags.append("+irq")
        if any(s[3] and s[2] for s in live):
            flags.append("+mutex")
        rows.append({"symbol": name, "addr": "%x" % addr, "size": size, "section": "bss" if kind in "bB" else "data", "where": where,
                     "class": cls, "flags": " ".join(flags), "write_on": w_on, "write_off": w_off, "read_on": r_on, "read_off": r_off,
                     "addr_taken": addr_taken, "write_init": w_init, "atomic_on": x_on, "sites": len(sites)})
    counts = collections.Counter(r["class"] for r in rows)
    for r in rows:
        print("%-9s %-28s %6d %-34s %s" % (r["class"], r["symbol"], r["size"], r["where"], r["flags"]))
        if r["class"] in ("WRITE-ON", "read-on"):
            if r["write_on"]:
                print("            written, interrupts possibly on: %s" % ", ".join(r["write_on"]))
            if r["atomic_on"]:
                print("            atomic, interrupts possibly on:  %s" % ", ".join(r["atomic_on"]))
            if r["write_off"]:
                print("            written, interrupts off:         %s" % ", ".join(r["write_off"]))
            if r["read_on"]:
                print("            read, interrupts possibly on:    %s" % ", ".join(r["read_on"][:12]) + (" ..." if len(r["read_on"]) > 12 else ""))
        if r["addr_taken"]:
            print("            address taken in:                %s" % ", ".join(r["addr_taken"][:12]) + (" ..." if len(r["addr_taken"]) > 12 else ""))
    print("\n%d data symbols: %s; %d with the address taken" % (len(rows), ", ".join("%s %d" % c for c in sorted(counts.items())),
                                                                sum(1 for r in rows if r["addr_taken"])))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(rows, f, indent=1)
    if a.csv:
        with open(a.csv, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["symbol", "size", "section", "where", "class", "flags", "write_on", "write_off", "read_on", "addr_taken"])
            for r in rows:
                w.writerow([r["symbol"], r["size"], r["section"], r["where"], r["class"], r["flags"], " ".join(r["write_on"]),
                            " ".join(r["write_off"]), " ".join(r["read_on"]), " ".join(r["addr_taken"])])
    return 0


if __name__ == "__main__":
    sys.exit(main())
