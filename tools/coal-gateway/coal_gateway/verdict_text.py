"""Verdicts, receipts and causes in words: one place for the command line (tools/coal) and the MCP tools."""
from .verdict import CLOCK

GUEST_S = 64e-9                         # guest seconds per instruction (icount shift=6)
NOT_COVERED = ("Not covered: thread orders beyond what these settings happen to move (one CPU, one schedule per input; 'passes' does not mean 'no race'), "
               "the network (the guest has none), and the difference between this emulated guest and your own machine.")


def _settings(case):
    out = ["seed %d" % case.seed] + (["clock %s" % case.clock] if case.clock != CLOCK else [])
    return ", ".join(out + ["%s=%s" % kv for kv in sorted(case.env.items())])


def run_line(name, o):
    return "%s: %s, %d million guest instructions, %.1f s here" % (name, o.word(), o.guest_insn // 1000000, o.host_s)


def verdict(case, runs):
    """runs: [(name, Outcome)]"""
    return "\n".join(["%s (%s)" % (case.command, _settings(case))] + [run_line(n, o) for n, o in runs] + ["--- output of the last run ---", runs[-1][1].output])


def verified(r):
    head = {True: "SAME: every claim of the receipt was computed again here", False: "DIFFERENT", None: "NOT CHECKED"}[r["same"]]
    return "\n".join([head] + ["  " + d for d in r["differences"]] + ["note: " + n for n in r["notes"]] +
                     [run_line("run %d" % (i + 1), o) for i, o in enumerate(r["runs"])])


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
