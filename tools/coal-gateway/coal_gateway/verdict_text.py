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
        missing = sum(len(getattr(tree, "left_out", {})) for _, tree in sides)
        if missing:
            head += " (not compared: the contents of %d file%s left out, named below)" % (missing, "" if missing == 1 else "s")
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
    sides = "".join("\n  %s with: %s" % (word, c[word + "_with"]) for word in ("passes", "fails") if word + "_with" in c)
    return "file %s (%s%s%s)%s%s" % (c["name"], c["change"], part, mode, sides, "\n" + c["diff"].rstrip("\n") if c.get("diff") else "")


COMPARED = {"messages": "Two failures count as the same when exit status, failed tests and error messages agree.",
            "names": "Two failures count as the same when exit status, failed tests and kinds of errors agree; the messages move with the random numbers, so they were not compared.",
            "part": "THESE GIVE ONLY SOME OF THE FAILURES of the failing side, with the same messages, and no other failure. The others have causes of their own, "
                    "which were not found: all of them together were too many for the runs. Run it again with one failing test.",
            "status": "The output names no failed test and no error that this tool knows, so ONLY THE EXIT STATUS was compared: this may be another failure than yours."}
LAST = 8                                # lines of output shown for each side of a comparison


def _last(output):
    return ["  | " + line[:200] for line in output.rstrip().split("\n")[-LAST:]]


def flipped(r):
    n = len(r["changes"])
    out = ["%s with %s, out of %d changed files and %d changed settings (%d runs, %.0f s):" % (
        "UNCERTAIN (%s). The verdict flips" % "; ".join(r["doubts"]) if r["doubts"] else "The verdict flips",
        "one change" if n == 1 else "%d changes together" % n, r["of_files"], r["of_settings"], r["runs"], r["host_s"])]
    out += [_change(c) for c in r["changes"]]
    out.append(COMPARED[r["compared"]])
    if r["compared"] == "messages" and r["vague"]:
        out[-1] = "Two failures count as the same when exit status, failed tests and messages agree, BUT THE MESSAGES DO NOT TELL THIS FAILURE FROM OTHERS:"
        out += ["  " + v for v in r["vague"]] + ["  A change that is not listed may be the bug, or a part of it."]
    if r["wording"]:
        out.append("Needed only for the wording: without these the failure is the same but for numbers, versions or names of tests in its messages:")
        for c in r["wording"]:
            lines = [x for x in c.get("diff", "").split("\n")[2:] if x[:1] in ("+", "-")]
            out += ["  %s%s" % (c["name"], ", %d of its %d changed blocks" % (c["blocks"], c["of_blocks"]) if c.get("blocks") else "")]
            out += ["    " + x[:200] for x in lines[:SHOWN]] + (["    and %d more lines" % (len(lines) - SHOWN)] if len(lines) > SHOWN else [])
    if r["whole"]:
        out.append("All of these changes together: that is the whole difference. No part of it gives this failure, so nothing was narrowed down.")
    out.append("Minimal: without any one of these (files, settings, blocks of lines) this failure does not appear%s. A smaller set of other changes may exist." % (", word for word" if r["wording"] else "") if r["minimal"] else
               "NOT minimal: the runs were used up; this set fails, a smaller one may too.")
    if r["undo_passes"]:
        out.append("The failing side without them passes.")
    elif r["undo"] is not None:
        same = r["undo"].output == r["failing"].output
        out.append("The failing side without them still %s%s: there is a second cause, or these are part of a change that only works as a whole. It ends with:" % (
            r["undo"].word(), ", with the same output" if same else ""))
        out += _last(r["undo"].output)
    if r["holds"] is not None:
        if r["holds"] == r["of_seeds"]:
            out.append("Holds under %d of %d other seeds." % (r["holds"], r["of_seeds"]))
        else:
            out.append("CHANCE MAY BE INVOLVED: it holds under only %d of %d other seeds, so do not blame the change alone. Try the seeds on one tree." % (r["holds"], r["of_seeds"]))
    if r["other_failures"]:
        out.append("Mixtures of the changes that failed in another way were not counted:")
        out += ["  " + how for how in r["other_failures"][:SHOWN]] + (["  and %d more" % (len(r["other_failures"]) - SHOWN)] if len(r["other_failures"]) > SHOWN else [])
    if r["cause_output"] is not None:
        out += ["--- the failing side ends with ---"] + _last(r["failing"].output) + ["--- the passing side with only these changes ends with ---"] + _last(r["cause_output"])
    return clean("\n".join(out + [NOT_COVERED]))


def _values(vs):
    return ", ".join("(unset)" if v is None else str(v) for v in vs) or "none"


def probed(r):
    b = r["base"]
    out = ["As given the command %s. %d runs, %.0f s; one setting changed at a time:" % (b.word(), r["runs"], r["host_s"])]
    # Without a control the seed cannot be told from timing: it also moves Python's hash seed, and so how long everything takes.
    chance = [a["name"] for a in r["axes"] if a["kind"] != "seed" and a["fails"] and a["passes"] and not a["matters"]]
    for a in r["axes"]:
        mixed = bool(a["fails"] and a["passes"])
        if a["matters"] and a["kind"] == "seed":
            line = "The verdict MOVES WITH THE SEED (random numbers, or timing, which the seed moves too): fails for %s; passes for %s" % (_values(a["fails"]), _values(a["passes"]))
            if chance:
                line += "\n  %s moved it too, though not under every seed: the command is sensitive to timing, or mixes this into its random numbers" % " and ".join(chance)
        elif a["matters"]:
            line = "%s MATTERS: fails for %s; passes for %s" % (a["name"], _values(a["fails"]), _values(a["passes"]))
        elif mixed:
            line = "%s is not to blame: the verdict moved for some values (%s), but that holds under only %d of %d other seeds, so it is chance" % (
                a["name"], _values(a["fails"] if b.exit_code == 0 else a["passes"]), a.get("holds", 0), a.get("of_seeds", 0))
        else:
            tried = len(a["fails"] + a["passes"]) - 1           # without the given one
            line = "%s does not matter for the %d other value%s tried" % (a["name"], tried, "" if tried == 1 else "s") if tried > 0 else "%s: no other value was tried" % a["name"]
        out.append(line)
        if a.get("between"):
            out.append("  the verdict changes when the guest starts between %s and %s UTC; the whole run takes %.0f guest seconds, so the moment the "
                       "program looks at lies up to that much later" % (*a["between"], b.guest_insn * GUEST_S))
    if not r["complete"]:
        out.append("The runs were used up before every value was tried.")
    if not any(a["matters"] for a in r["axes"]):
        out.append("No cause found among these values.")
    return clean("\n".join(out + [NOT_COVERED]))
