"""Verdicts, receipts and causes in words: one place for the command line (tools/coal) and the MCP tools."""
import json

from .verdict import CLOCK

GUEST_S = 64e-9                         # guest seconds per instruction (icount shift=6)
NOT_COVERED = ("Not covered: thread orders beyond what these settings happen to move (one CPU, one schedule per input; 'passes' does not mean 'no race'), "
               "the network (the guest has none), and the difference between this emulated guest and your own machine.")


SHOWN = 5                               # names in a list of files that were left out


def clean(text):
    """The text with nothing in it that UTF-8 cannot say (bytes of a Latin-1 file name): it goes to a terminal or into JSON."""
    return text.encode("utf-8", "backslashreplace").decode()


def _settings(case):
    out = ["seed %d" % case.seed] + (["clock %s" % case.clock] if case.clock != CLOCK else [])
    return ", ".join(out + ["%s=%s" % kv for kv in sorted(case.env.items())])


def run_line(name, o):
    waited = ", after %.0f s of waiting for another guest" % o.waited_s if o.waited_s >= 1 else ""
    return "%s: %s, %d million guest instructions, %.1f s here%s" % (name, o.word(), o.guest_insn // 1000000, o.host_s, waited)


def _names(names):
    more = len(names) - SHOWN
    return ", ".join(names[:SHOWN]) + (" and %d more" % more if more > 0 else "")


def left_out(sides):
    """sides: [(name, tree)]. Lines about the files that are not in the trees; the first kind is counted in a receipt."""
    out = []
    for name, tree in sides:
        missing, ignored = getattr(tree, "left_out", {}), getattr(tree, "ignored", [])
        if missing:
            out.append("LEFT OUT of %s: %d: %s" % (name, len(missing), _names(["%s (%s)" % (json.dumps(p, ensure_ascii=False)[1:-1], w) for p, w in sorted(missing.items())])))
        if ignored:
            out.append("not in %s, because git ignores it: %s" % (name, _names([json.dumps(p, ensure_ascii=False)[1:-1] for p in sorted(ignored)])))
    return out


def verdict(case, runs, sides=()):
    """runs: [(name, Outcome)], sides: [(name, tree)]"""
    return clean("\n".join(["%s (%s)" % (case.command, _settings(case))] + left_out(sides) + [run_line(n, o) for n, o in runs] +
                           ["--- output of the last run ---", runs[-1][1].output]))


def _subject(r):
    """What a receipt is about. Its strings come from somebody else: written as JSON, they cannot pretend to be lines of this answer."""
    case = r["case"]
    out = ["The receipt is about: %s" % json.dumps(case["command"], ensure_ascii=False),
           "  image %s, seed %d, clock %s, %d MiB, at most %d guest seconds" % (json.dumps(r["guest"]["image"]), case["seed"], case["clock"], case["memory_mb"], case["timeout_s"]),
           "  env: %s" % (json.dumps(case["env"], ensure_ascii=False, sort_keys=True) if case["env"] else "none")]
    if len(r["runs"]) == 2:
        out.append("  run 1 is the older tree%s, run 2 the tree" % (" with %s of the newer one" % json.dumps(r["overlay"], ensure_ascii=False) if r.get("overlay") else ""))
    return out


def verified(v, sides=()):
    claims = v["receipt"]["runs"]
    if v["same"]:
        head = "SAME: the inputs, output, exit status and instruction count of the receipt were computed again here"
        if v["unchecked"]:
            head += ", EXCEPT these claims, which are not true of this machine and were not checked:"
    elif v["other_verdict"]:
        said = ["times out" if c["timeout"] else "exit status %d" % c["exit_code"] for c in claims]
        head = "DIFFERENT VERDICT: the receipt says %s, here it is %s" % (
            " and ".join(said), " and ".join("times out" if o.timeout else "exit status %d" % o.exit_code for o in v["runs"]))
    else:
        head = "NOT CHECKED" if v["same"] is None else "DIFFERENT"
    return clean("\n".join([head] + ["  " + d for d in (v["differences"] or v["unchecked"])] + (["not checked: " + d for d in v["unchecked"]] if v["differences"] else []) +
                           ["note: " + n for n in v["notes"]] + _subject(v["receipt"]) + left_out(sides) +
                           [run_line("run %d" % (i + 1), o) for i, o in enumerate(v["runs"])]))


def _change(c):
    if c["kind"] != "file":
        return "%s %s: fails with %s, passes with %s" % (c["kind"], c["name"] if c["kind"] == "env" else "",
                                                       *(("nothing" if c[k] is None else c[k]) for k in ("fails_with", "passes_with")))
    part = ", %d of its %d changed blocks" % (c["blocks"], c["of_blocks"]) if c.get("blocks") else ""
    mode = ", mode %s" % c["mode"] if c.get("mode") else ""
    return "file %s (%s%s%s)%s" % (c["name"], c["change"], part, mode, "\n" + c["diff"].rstrip("\n") if c.get("diff") else "")


def flipped(r):
    n = len(r["changes"])
    out = ["The verdict flips with %s, out of %d changed files and %d changed settings (%d runs, %.0f s):" % (
        "one change" if n == 1 else "%d changes together" % n, r["of_files"], r["of_settings"], r["runs"], r["host_s"])]
    out += [_change(c) for c in r["changes"]]
    out.append("Minimal: leaving out any one of these stops the failure." if r["minimal"] else
               "NOT minimal: the runs were used up; this set fails, a smaller one may too.")
    if r["undo_passes"] is not None:
        out.append("The failing side without them passes." if r["undo_passes"] else "The failing side without them still does not pass: it has another problem too.")
    if r["holds"] is not None:
        if r["holds"] == r["of_seeds"]:
            out.append("Holds under %d of %d other seeds." % (r["holds"], r["of_seeds"]))
        else:
            out.append("CHANCE IS INVOLVED: it holds under only %d of %d other seeds, so do not blame the change alone. Try the seeds on one tree." % (r["holds"], r["of_seeds"]))
    if r["other_failures"]:
        out.append("Some mixtures of the changes failed in another way (%s); they were not counted." % ", ".join(r["other_failures"]))
    return "\n".join(out + [NOT_COVERED])


def _values(vs):
    return ", ".join("(unset)" if v is None else str(v) for v in vs) or "none"


def probed(r):
    b = r["base"]
    out = ["As given the command %s. %d runs, %.0f s; one setting changed at a time:" % (b.word(), r["runs"], r["host_s"])]
    for a in r["axes"]:
        mixed = bool(a["fails"] and a["passes"])
        if a["matters"]:
            line = "%s MATTERS: fails for %s; passes for %s" % (a["name"], _values(a["fails"]), _values(a["passes"]))
        elif mixed:
            line = "%s is not to blame: the verdict moved for some values (%s), but that holds under only %d of %d other seeds, so it is chance" % (
                a["name"], _values(a["fails"] if b.exit_code == 0 else a["passes"]), a.get("holds", 0), a.get("of_seeds", 0))
        else:
            line = "%s does not matter for the %d values tried" % (a["name"], len(a["fails"] + a["passes"]))
        out.append(line)
        if a.get("between"):
            out.append("  the verdict changes when the guest starts between %s and %s UTC; the whole run takes %.0f guest seconds, so the moment the "
                       "program looks at lies up to that much later" % (*a["between"], b.guest_insn * GUEST_S))
    if not r["complete"]:
        out.append("The runs were used up before every value was tried.")
    if not any(a["matters"] for a in r["axes"]):
        out.append("No cause found among these values.")
    return "\n".join(out + [NOT_COVERED])
