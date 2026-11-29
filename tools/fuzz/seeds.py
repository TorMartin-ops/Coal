#!/usr/bin/env python3
"""Writes the security seed programs into corpus/: forged rt_sigreturn frames, control message chains and arch_prctl
values that once broke (or could have broken) the kernel. Deterministic; run it again after changing a generator.

    seeds.py [--out DIR]
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import prog as P  # noqa: E402
import syscalls as sc  # noqa: E402

A = sc.ARENA_BASE
CONST, RESULT, ARENA, ARENA32 = P.CONST, P.RESULT, P.ARENA, P.ARENA32


def call(p, name, *args):
    p.calls.append({"nr": P.SYS_BY_NAME[name].nr, "name": name, "args": [list(a) for a in args]})
    return len(p.calls) - 1


def c(v):
    return (CONST, v & ((1 << 64) - 1))


def frame(p, rip=A + 0x1000, rsp=A + 0x8000, eflags=0x202, cs=0x33, ss=0x2b, mxcsr=None, fpstate_bad=False):
    """A sigreturn frame with the given context; returns the arena offset (what forged_sigreturn takes)."""
    off = p.alloc(960)
    regs = [0] * 15
    fp = 0
    fx = bytearray(512)
    if mxcsr is not None:
        struct.pack_into("<II", fx, 24, mxcsr, 0xffff)
        fp = A + off + (449 if fpstate_bad else 448)
    sc_ = struct.pack("<15Q", *regs) + struct.pack("<3Q", rsp, rip, eflags) + struct.pack("<4H", cs, 0, 0, ss)
    sc_ += struct.pack("<5Q", 0, 0, 0, 0, fp) + bytes(64)
    uc = struct.pack("<2Q", 0, 0) + struct.pack("<QiiQ", A + 0x9000, 0, 0, 0x2000) + sc_ + struct.pack("<Q", 0)
    p.blobs[off] = struct.pack("<Q", A + 0x1000) + uc + bytes(128) + bytes(448 - 8 - len(uc) - 128) + bytes(fx)
    assert len(p.blobs[off]) == 960
    return off


def forged(name, **kw):
    p = P.Prog()
    call(p, "forged_sigreturn", (ARENA, frame(p, **kw)))
    return name, p


def ctl_program(name, cmsgs, clen=None, sock_type=1):
    """socketpair, then sendmsg of the control messages, then recvmsg of them."""
    p = P.Prog()
    out = p.alloc(16)
    call(p, "socketpair", c(1), c(sock_type), c(0), (ARENA, out))
    off = p.alloc(2048)
    ctl = b"".join(cmsgs)
    iov = struct.pack("<QQ", A + off + 1024, 1)
    hdr = struct.pack("<QI4xQQQQI4x", 0, 0, A + off + 512, 1, A + off + 64, len(ctl) if clen is None else clen, 0)
    data = (hdr + bytes(64 - len(hdr)) + ctl).ljust(512, b"\0") + iov.ljust(512, b"\0") + b"x" * 512 + bytes(512)
    p.blobs[off] = data[:2048]
    call(p, "sendmsg", (ARENA32, out), (ARENA, off), c(0))
    roff = p.alloc(2048)
    rhdr = struct.pack("<QI4xQQQQI4x", 0, 0, A + roff + 512, 1, A + roff + 64, 256, 0)
    p.blobs[roff] = (rhdr + bytes(64 - len(rhdr))).ljust(512, b"\0") + iov.ljust(512, b"\0")[:16].replace(
        struct.pack("<Q", A + off + 1024), struct.pack("<Q", A + roff + 1024)).ljust(512, b"\0") + bytes(1024)
    call(p, "recvmsg", (ARENA32, out + 4), (ARENA, roff), c(0))
    return name, p


def chain_program():
    """Sockets passed over sockets, each carrying the next: closing the first must not recurse."""
    p = P.Prog()
    outs = []
    for _ in range(4):
        o = p.alloc(16)
        outs.append(o)
        call(p, "socketpair", c(1), c(1), c(0), (ARENA, o))
    for i in range(3):
        off = p.alloc(2048)
        fd = 3 + 2 * (i + 1)                                    # one end of the next pair
        ctl = sc._cmsg(1, 1, struct.pack("<I", fd))
        iov = struct.pack("<QQ", A + off + 1024, 1)
        hdr = struct.pack("<QI4xQQQQI4x", 0, 0, A + off + 512, 1, A + off + 64, len(ctl), 0)
        p.blobs[off] = ((hdr + bytes(64 - len(hdr)) + ctl).ljust(512, b"\0") + iov.ljust(512, b"\0") + b"x" * 512 + bytes(512))[:2048]
        call(p, "sendmsg", (ARENA32, outs[i]), (ARENA, off), c(0))
    for o in outs:
        call(p, "close", (ARENA32, o))
        call(p, "close", (ARENA32, o + 4))
    return "scm_chain", p


def arch_prctl(name, code, value):
    p = P.Prog()
    call(p, "arch_prctl", c(code), c(value))
    out = p.alloc(16)
    call(p, "arch_prctl", c(code + 2), (ARENA, out))
    return name, p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "corpus"))
    out = ap.parse_args().out
    wrap = (1 << 64) - 16
    progs = [
        forged("sigreturn_plain"),
        forged("sigreturn_noncanonical_rip", rip=0x0000800000000000),
        forged("sigreturn_kernel_rip", rip=0xffffffff80100000),
        forged("sigreturn_noncanonical_rsp", rsp=0x8000000000000000),
        forged("sigreturn_kernel_selectors", cs=0x08, ss=0x10),
        forged("sigreturn_null_selectors", cs=0, ss=0),
        forged("sigreturn_flags_iopl_nt_vm", eflags=0x3202 | 0x4000 | 0x20000),
        forged("sigreturn_flags_all", eflags=(1 << 64) - 1),
        forged("sigreturn_mxcsr_reserved", mxcsr=0xffffffff),
        forged("sigreturn_mxcsr_daz_bit", mxcsr=0x1f80 | 0x40),
        forged("sigreturn_fpstate_misaligned", mxcsr=0x1f80, fpstate_bad=True),
        ctl_program("scm_rights_wrap", [sc._cmsg(1, 1, struct.pack("<I", 3), wrap)]),
        ctl_program("scm_cred_wrap", [sc._cmsg(1, 2, struct.pack("<III", 1, 0, 0), (1 << 64) - 12)]),
        ctl_program("scm_cred_wrap2", [sc._cmsg(1, 2, struct.pack("<III", 1, 0, 0), 0xfffffffffffffff8)]),
        ctl_program("scm_short_len", [sc._cmsg(1, 1, struct.pack("<I", 3), 15)]),
        ctl_program("scm_zero_len", [sc._cmsg(1, 1, struct.pack("<I", 3), 0)]),
        ctl_program("scm_many_fds", [sc._cmsg(1, 1, struct.pack("<100I", *([3] * 100)))]),
        ctl_program("scm_rights_self", [sc._cmsg(1, 1, struct.pack("<I", 4))]),
        ctl_program("scm_rights_seqpacket", [sc._cmsg(1, 1, struct.pack("<I", 3))], sock_type=5),
        ctl_program("scm_two_messages", [sc._cmsg(1, 2, struct.pack("<III", 1, 0, 0)), sc._cmsg(1, 1, struct.pack("<I", 3))]),
        ctl_program("scm_controllen_huge", [sc._cmsg(1, 1, struct.pack("<I", 3))], clen=1 << 40),
        chain_program(),
        arch_prctl("arch_set_fs_noncanonical", 0x1002, 0x0000800000000000),
        arch_prctl("arch_set_gs_noncanonical", 0x1001, 0x8000000000000000),
        arch_prctl("arch_set_gs_kernel", 0x1001, 0xffffffff80000000),
        arch_prctl("arch_set_fs_boundary", 0x1002, 0x00007ffffffff000 + 0x1000),
        arch_prctl("arch_set_gs_user", 0x1001, A + 0x1000),
    ]
    os.makedirs(out, exist_ok=True)
    for name, p in progs:
        with open(os.path.join(out, "sec_%s.json" % name), "w") as f:
            f.write(p.to_json())
    print("%d seed programs in %s" % (len(progs), out))


if __name__ == "__main__":
    main()
