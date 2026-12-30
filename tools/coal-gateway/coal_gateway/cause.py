"""Why did the verdict flip? Changes one thing at a time between a side that fails and a side that passes, and reruns the command.

    why_flipped(guest, Side(tree, case), Side(tree, case))   a minimal set of changes that gives the same failure: changed files, then
                                                             changed blocks of lines in them, seed, clock and environment variables
    probe(guest, tree, case, seeds, clocks, env)             no passing side: which seeds, start times or variables change the verdict

"The same failure" is more than the same exit status, which is 1 for nearly every way in which a test can fail: half of a harmless
renaming fails too. Failures are compared by what the output says about them (failure.py): failed tests and error messages. That is a
way to compare two runs of one search; receipts, verify() and probe() do not use it. An answer is given without a doubt only when the
messages are complete and tell this failure from others.

A rerun of the same inputs gives the same verdict (verdict.py), so one run per question is enough. That also means that a test which
depends on chance is not noisy here, only sensitive: any change may move it. Every cause is therefore run again under other seeds, and one
that does not hold there is not blamed."""
import datetime
import difflib
import hashlib
import re
from dataclasses import dataclass, replace

from . import verdict
from .errors import ToolError
from .failure import brief, moving, signature, vague
from .trees import digest

OTHER_SEEDS = (7919, 104729, 15485863)            # added to the seed of the case, for the control runs
MAX_RUNS = 100
WAITING = "waiting: another Coal guest of this user is running"
RESERVE = 7                             # runs that the search leaves for the controls of its answer (when it may use many)
SECOND = 4                              # one run in so many is kept for trying changes alone (see why_flipped)
CLOCKS = ("2026-01-01T12:00:00", "2026-01-01T23:30:00", "2026-03-31T12:00:00", "2026-12-31T23:59:00", "2028-02-29T12:00:00")
CLOCK_STEP_S = 60                       # how exactly the start time of a flip is searched


@dataclass
class Side:
    tree: dict
    case: object


class OutOfRuns(Exception):
    pass


class Runner:
    """Runs sides on one guest and remembers the outcomes by content."""

    def __init__(self, guest, max_runs=MAX_RUNS, log=None, cancelled=lambda: False):
        self.guest, self.max_runs, self.log, self.cancelled = guest, max_runs, log or (lambda text: None), cancelled
        self.seen, self.runs, self.host_s = {}, 0, 0.0

    def __call__(self, side, what):
        c = side.case
        key = (digest(side.tree), c.command, c.seed, c.clock, tuple(sorted(c.env.items())), c.memory_mb, c.timeout_s)
        if key not in self.seen:
            if self.cancelled():
                raise ToolError("cancelled after %d runs" % self.runs)
            if self.runs >= self.max_runs:
                raise OutOfRuns()
            self.runs += 1
            try:
                self.seen[key] = o = verdict.run(self.guest, side.tree, c, lambda: self.log(WAITING))
            except verdict.NoVerdict as e:
                self.seen[key] = e
                self.log("run %d: %s: no verdict" % (self.runs, what))
                raise
            self.host_s += o.host_s
            self.log("run %d: %s: %s (%.1f s%s)" % (self.runs, what, o.word(), o.host_s, " and %.0f s of waiting" % o.waited_s if o.waited_s >= 1 else ""))
        if isinstance(self.seen[key], ToolError):
            raise self.seen[key]
        return self.seen[key]


# --- the same failure? ----------------------------------------------------------------------------------------------------

def _alike(level, a, b, moves=()):
    """Whether outcome a is the failure b. level: "messages", "names" (failed tests and kinds of errors), "masked" (messages without numbers,
    versions and names of tests), "status", or "part": some of the failures of b, with their messages, and no other."""
    if a.verdict() != b.verdict() or level == "status":
        return a.verdict() == b.verdict()
    if level == "part":
        return bool(signature(a.output)) and set(signature(a.output, moves=moves)) <= set(signature(b.output, moves=moves))
    return signature(a.output, level, moves) == signature(b.output, level, moves)


def _level(run, failing, bad, seed_differs):
    """How to compare failures with this one, whether other random numbers leave that alone, and the tests whose messages they move. A number
    that moves with the seed ("0.37 != 0.5") would move with any change too, so it is not used."""
    if not signature(bad.output):
        return "status", True, {}
    if seed_differs:
        return "messages", False, {}
    again = run(_seeded(failing, OTHER_SEEDS[0]), "control: fails with another seed?")
    moves = moving(bad.output, again.output) if again.verdict() == bad.verdict() else None
    if moves is not None:
        return "messages", True, moves
    return ("names", True, {}) if _alike("names", again, bad) else ("messages", False, {})


def minimal(items, fails):
    """Delta debugging (Zeller's ddmin). fails(all items) is true and fails([]) is false; returns a list that still fails and of which no
    single item can be left out. It is minimal in that sense; a smaller set that is no part of it may exist."""
    n = 2
    while len(items) > 1:
        size = [len(items) * i // n for i in range(n + 1)]
        parts = [items[a:b] for a, b in zip(size, size[1:])]
        part = next((p for p in parts if fails(p)), None)
        if part is not None:
            items, n = part, 2
            continue
        rests = [items[:a] + items[b:] for a, b in zip(size, size[1:])] if n > 2 else []       # with two parts a rest is the other part
        rest = next((r for r in rests if fails(r)), None)
        if rest is not None:
            items, n = rest, n - 1
        elif n >= len(items):
            break
        else:
            n = min(len(items), 2 * n)
    return items


# --- the differences between two sides ------------------------------------------------------------------------------------
# A change is ("file", path), ("block", path, number), ("mode", path), ("seed",), ("clock",) or ("env", name).


def _lines(data):
    """Lines end with a line feed and nothing else: a form feed inside a line does not end it."""
    return re.findall("[^\n]*\n|[^\n]+", data.decode("utf-8", "surrogateescape"))


def _shown(lines, carriage_returns):
    """Lines of a diff for a reader: bytes that are no UTF-8 as \\xe9, and, where the two sides end lines differently, \\r as such."""
    out = [line.encode("utf-8", "surrogateescape").decode("utf-8", "backslashreplace") for line in lines]
    return [line.replace("\r", "\\r") for line in out] if carriage_returns else out


def _brief(entry):
    if entry[0] == "l":
        return "link to " + entry[1].decode("utf-8", "backslashreplace")
    return "%d bytes, SHA-256 %s" % (len(entry[1]), hashlib.sha256(entry[1]).hexdigest()[:16])


def _blocks(old, new):
    """The changed blocks of lines: [(from, to, new lines)] with line numbers in the old text."""
    a, b = _lines(old), _lines(new)
    ops = difflib.SequenceMatcher(None, a, b, autojunk=len(a) > 5000).get_opcodes()
    return [(i1, i2, b[j1:j2]) for tag, i1, i2, j1, j2 in ops if tag != "equal"]


def _is_text(entry):
    return entry is not None and entry[0] != "l" and b"\0" not in entry[1]


class Changes:
    """What leads from the passing side to the failing one."""

    def __init__(self, passing, failing):
        self.a, self.b = passing, failing
        self.files = sorted(p for p in set(passing.tree) | set(failing.tree) if passing.tree.get(p) != failing.tree.get(p))
        self.axes = [(k,) for k in ("seed", "clock") if getattr(passing.case, k) != getattr(failing.case, k)]
        ea, eb = passing.case.env, failing.case.env
        self.axes += [("env", k) for k in sorted(set(ea) | set(eb)) if ea.get(k) != eb.get(k)]
        self.blocks = {}

    def all(self):
        return self.axes + [("file", p) for p in self.files]

    def split(self, change):
        """A changed text file as its blocks of lines; anything else, or a file with one block, stays one change."""
        path = change[1] if change[0] == "file" else None
        old, new = self.a.tree.get(path), self.b.tree.get(path)
        if not (_is_text(old) and _is_text(new)):
            return [change]
        if path not in self.blocks:
            self.blocks[path] = _blocks(old[1], new[1])
        out = [("block", path, i) for i in range(len(self.blocks[path]))] + ([("mode", path)] if old[0] != new[0] else [])
        return out if len(out) > 1 else [change]

    def apply(self, changes, backwards=False):
        """The passing side with these changes (backwards: the failing side without them)."""
        tree, case = dict(self.a.tree), replace(self.a.case, env=dict(self.a.case.env))
        chosen = set(changes)
        if backwards:
            split = {c[1] for c in chosen if c[0] in ("block", "mode")}
            every = [c for f in self.all() for c in (self.split(f) if f[0] == "file" and f[1] in split else [f])]
            chosen = set(every) - chosen
        for c in chosen:
            if c[0] == "file":
                if c[1] in self.b.tree:
                    tree[c[1]] = self.b.tree[c[1]]
                else:
                    tree.pop(c[1], None)
            elif c[0] == "env":
                case.env.pop(c[1], None)
                if c[1] in self.b.case.env:
                    case.env[c[1]] = self.b.case.env[c[1]]
            elif c[0] in ("seed", "clock"):
                case = replace(case, **{c[0]: getattr(self.b.case, c[0])})
        for path in {c[1] for c in chosen if c[0] in ("block", "mode")}:
            kind, data = self.a.tree[path]
            text = _lines(data)
            for i in sorted((c[2] for c in chosen if c[0] == "block" and c[1] == path), reverse=True):
                start, end, new = self.blocks[path][i]
                text[start:end] = new
            tree[path] = (self.b.tree[path][0] if ("mode", path) in chosen else kind, "".join(text).encode("utf-8", "surrogateescape"))
        return Side(tree, case)

    def describe(self, changes):
        """The changes for a reader: [{"kind", ...}], the ones in files as one unified diff per file."""
        out = []
        for c in [c for c in self.axes if c in changes]:
            get = (lambda s, c=c: s.case.env.get(c[1])) if c[0] == "env" else (lambda s, c=c: getattr(s.case, c[0]))
            out.append({"kind": c[0], "name": c[-1], "passes_with": get(self.a), "fails_with": get(self.b)})
        side = self.apply(changes)
        for path in sorted({c[1] for c in changes if c[0] in ("file", "block", "mode")}):
            old, new = self.a.tree.get(path), side.tree.get(path)
            d = {"kind": "file", "name": path, "change": "added" if old is None else "deleted" if new is None else "changed",
                 "blocks": sum(c[0] == "block" and c[1] == path for c in changes) or None, "of_blocks": len(self.blocks.get(path, [])) or None}
            if all(x is None or _is_text(x) for x in (old, new)):
                marks = bool(old and new) and old[1].count(b"\r\n") != new[1].count(b"\r\n")
                before, after = (_shown(_lines(x[1]) if x else [], marks) for x in (old, new))
                d["diff"] = "".join(line if line.endswith("\n") else line + "\n\\ No newline at end of file\n" for line in difflib.unified_diff(
                    before, after, "passes/" + path if old else "/dev/null", "fails/" + path if new else "/dev/null"))
            else:
                d.update({k: _brief(x) for k, x in (("passes_with", old), ("fails_with", new)) if x})
            if old and new and old[0] != new[0]:
                d["mode"] = "%s -> %s" % (old[0], new[0])
            out.append({k: v for k, v in d.items() if v is not None})
        return out


# --- two sides ------------------------------------------------------------------------------------------------------------


def why_flipped(guest, failing, passing, max_runs=MAX_RUNS, log=None, cancelled=lambda: False):
    """A minimal set of changes that makes the passing side fail in the same way as the failing one. "compared" says what "the same way"
    meant (see _level), and _doubts() what speaks against the answer.

    Between two versions that differ in many ways there may be a cause for every failed test, and all of them together are a long answer
    or none. When that search runs out or narrows nothing, every change that is left is tried alone, the files with the fewest changes first, until one
    gives some of the failures and no other."""
    if failing.case.command != passing.case.command:
        raise ToolError("both sides must run the same command")
    run = Runner(guest, max(2, max_runs), log, cancelled)
    bad, good = run(failing, "the failing side"), run(passing, "the passing side")
    if good.exit_code != 0 or bad.verdict() == good.verdict():
        raise ToolError("nothing flips: the side that should fail %s, the side that should pass %s\n--- output that should pass ---\n%s" % (
            bad.word(), good.word(), good.output[-1000:]))
    ch = Changes(passing, failing)
    other = {}                                                  # broken in another way, by half a change perhaps: how -> the outcomes

    def search(level):
        """(the changes found, whether the search came to its end)"""
        def fails(changes):
            try:
                o = run(ch.apply(changes), "with %d of the changes" % len(changes))
            except verdict.NoVerdict as e:
                other.setdefault("no verdict: " + str(e).split("\n")[0][:200], []).append(None)
                return False
            if _alike(level, o, bad, moves):
                found[:] = changes                              # the best answer so far, should the runs run out
                return True
            if o.verdict() != good.verdict():
                seen = other.setdefault(_how(o, bad), [])
                if o not in seen:
                    seen.append(o)
            return False
        found = ch.all()
        try:
            minimal(list(found), fails)
            finer = [c for f in found for c in ch.split(f)]
            if finer != found:
                found = finer
                minimal(list(found), fails)
        except OutOfRuns:
            return found, False
        return found, True

    try:
        level, steady, moves = _level(run, failing, bad, ("seed",) in ch.axes)
    except OutOfRuns:
        level, steady, moves = "messages", False, {}
    many, several = run.max_runs >= 4 * RESERVE, level == "messages" and len(signature(bad.output)) > 1
    if many:                                                    # an answer that is not minimal is still checked
        run.max_runs -= RESERVE + (max_runs // SECOND if several else 0)
    found, done = search(level)
    if several and (not done or _whole(ch, found) and other):
        run.max_runs = max_runs - (RESERVE if many else 0)
        one = _alone(run, ch, bad, found, moves)
        if one:
            found, done, level = [one], True, "part"
    wording = _wording(run, ch, bad, found) if done and level == "messages" else []
    run.max_runs = max(2, max_runs)
    side = ch.apply(found)
    out = {"changes": ch.describe(found), "minimal": done, "of_files": len(ch.files), "of_settings": len(ch.axes), "compared": level,
           "whole": done and _whole(ch, found) and len(_pieces(ch, found)) > 1, "wording": ch.describe(wording), "vague": [], "other_failures": sorted(other), "failing": bad, "passing": good, "cause_output": None, "undo": None,
           "undo_passes": None, "holds": None, "of_seeds": None}
    try:
        out["cause_output"] = run(side, "the changes that were found").output
        if level in ("messages", "part"):
            out["vague"] = vague(bad.output, out["cause_output"], moves) if level == "messages" else vague(out["cause_output"], bad.output, moves)
        try:
            out["undo"] = run(ch.apply(found, backwards=True), "the failing side without them")
            out["undo_passes"] = out["undo"].exit_code == 0
        except verdict.NoVerdict:
            pass
        if ("seed",) not in found:                              # chance, or the change?
            out["holds"], out["of_seeds"] = _holds(run, side, passing, (lambda o: _alike(level, o, bad, moves)) if steady else lambda o: o.exit_code != 0)
    except OutOfRuns:
        pass
    out.update(runs=run.runs, host_s=run.host_s, settings=failing.case, doubts=_doubts(out))
    return out


def _wording(run, ch, bad, found):
    """Those of the changes found without which the failure is the same but for numbers, versions and names of tests in its messages."""
    if len(found) < 2:
        return []

    def fails(changes):
        try:
            return _alike("masked", run(ch.apply(changes), "wording? %d of the changes" % len(changes)), bad)
        except verdict.NoVerdict:
            return False
    try:
        left = minimal(list(found), fails)
    except OutOfRuns:
        return []
    return [c for c in found if c not in left]


def _pieces(ch, changes):
    return {c for f in changes for c in (ch.split(f) if f[0] == "file" else [f])}


def _alone(run, ch, bad, found, moves):
    """A single one of the changes `found` that gives some of the failures of `bad` and no other, or None."""
    names = {c[1] for c in found if c[0] in ("file", "block", "mode")}
    for part in sorted((ch.split(f) for f in ch.all() if f in found or f[0] == "file" and f[1] in names), key=len):
        for c in (c for c in part if c in _pieces(ch, found)):
            try:
                if _alike("part", run(ch.apply([c]), "one change alone"), bad, moves):
                    return c
            except verdict.NoVerdict:
                pass
            except OutOfRuns:
                return None
    return None


def _whole(ch, found):
    """Whether `found` is every change there is."""
    return not _pieces(ch, ch.all()) - _pieces(ch, found)


def _how(o, bad):
    """How an outcome differs from the failure that is looked for, in a few words."""
    if o.verdict() != bad.verdict():
        return o.word()
    new = [e for e in signature(o.output) if e not in signature(bad.output)]
    return "%s, but %s" % (o.word(), brief(new[0])[:200] if new else "without some of the errors")


def _doubts(r):
    """Why the changes that were found may not be the cause: short texts, for verdict_text and for programs."""
    return [name for name, true in (("compared by exit status only", r["compared"] == "status"), ("messages were not compared", r["compared"] == "names"),
                                    ("gives only some of the failures", r["compared"] == "part"), *((v, True) for v in r["vague"]),
                                    ("some of the changes are needed only for the wording", bool(r["wording"])),
                                    ("the runs were used up", not r["minimal"]), ("still fails without them", r["undo_passes"] is False),
                                    ("not checked without them", r["undo_passes"] is None), ("chance", r["holds"] != r["of_seeds"]),
                                    ("not checked with other seeds", r["of_seeds"] is None and all(c["kind"] != "seed" for c in r["changes"]))) if true]


def _seeded(side, extra):
    return Side(side.tree, replace(side.case, seed=(side.case.seed + extra) % (1 << 31)))


def _holds(run, failing, passing, fails=lambda o: o.exit_code != 0):
    """Under how many other seeds the two sides still fail and pass: (that many, of how many)."""
    holds = 0
    for extra in OTHER_SEEDS:
        holds += fails(run(_seeded(failing, extra), "control: fails with another seed?")) and run(_seeded(passing, extra), "control: passes with another seed?").exit_code == 0
    return holds, len(OTHER_SEEDS)


# --- one side: which setting matters? -----------------------------------------------------------------------------------


def _bisect(run, side, early, late):
    """The start time at which the verdict changes between two times that differ, to CLOCK_STEP_S seconds."""
    a, b = (datetime.datetime.fromisoformat(t) for t in (early, late))
    first = run(_at(side, early), "clock " + early).verdict()
    while (b - a).total_seconds() > CLOCK_STEP_S:
        mid = a + datetime.timedelta(seconds=int((b - a).total_seconds()) // 2)
        if run(_at(side, mid.isoformat()), "clock " + mid.isoformat()).verdict() == first:
            a = mid
        else:
            b = mid
    return a.isoformat(), b.isoformat()


def _at(side, clock):
    return Side(side.tree, replace(side.case, clock=clock))


def check_values(seeds, clocks, names=("try_seeds", "try_clocks")):
    """ToolError unless probe() can use them; before any guest runs, and with the caller's names for them."""
    if not isinstance(seeds, (list, tuple)) or not isinstance(clocks, (list, tuple)):
        raise ToolError("not usable: %s must be a list" % names[isinstance(seeds, (list, tuple))])
    bad = [verdict.bad_number(names[0], s, *verdict.SEEDS) for s in seeds] + [verdict.bad_clock(names[1], c) for c in clocks]
    if any(bad):
        raise ToolError("not usable: " + ", ".join(b for b in bad if b))


def probe(guest, tree, case, seeds=tuple(range(1, 11)), clocks=CLOCKS, env=None, max_runs=MAX_RUNS, log=None, cancelled=lambda: False):
    """Varies one setting at a time around `case`. env: name -> values to try (None: unset)."""
    check_values(seeds, clocks)
    run = Runner(guest, max_runs, log, cancelled)
    here = Side(tree, case)
    base = run(here, "as given")
    axes = [("seed", "seed", [(s, Side(tree, replace(case, seed=s))) for s in seeds if s != case.seed]),
            ("clock", "clock", [(c, _at(here, c)) for c in sorted(set(clocks)) if c != case.clock])]
    for name, values in sorted((env or {}).items()):
        rows = []
        for v in values:
            e = {k: x for k, x in dict(case.env, **{name: v}).items() if x is not None}
            if e != case.env:
                rows.append((v, Side(tree, replace(case, env=e))))
        axes.append(("env", name, rows))
    out, pair, complete = [], None, True
    for kind, name, rows in axes:
        a = {"kind": kind, "name": name, "fails": [], "passes": [], "matters": False}
        given = case.seed if kind == "seed" else case.clock if kind == "clock" else case.env.get(name)
        try:
            tried = [(given, here)]
            for value, side in rows:
                run(side, "%s %s" % (name, value))
                tried.append((value, side))
            tried.sort(key=lambda t: (t[0] is None, t[0]))
            flipped = [(v, s) for v, s in tried if (run(s, "").exit_code == 0) != (base.exit_code == 0)]
            if flipped and kind != "seed":                      # the control: another seed must not undo it
                good, bad = (flipped[0][1], here) if base.exit_code else (here, flipped[0][1])
                a["holds"], a["of_seeds"] = _holds(run, bad, good)
            a["matters"] = bool(flipped) and a.get("holds", 1) == a.get("of_seeds", 1)
            if a["matters"] and kind == "clock":
                i = next(i for i in range(1, len(tried)) if (run(tried[i][1], "").exit_code == 0) != (run(tried[i - 1][1], "").exit_code == 0))
                a["between"] = _bisect(run, here, tried[i - 1][0], tried[i][0])
            if flipped and pair is None and a["matters"]:
                pair = (flipped[0][1], here) if base.exit_code == 0 else (here, flipped[0][1])
        except OutOfRuns:
            complete = False
        for value, side in tried:
            a["passes" if run(side, "").exit_code == 0 else "fails"].append(value)
        out.append(a)
    return {"base": base, "axes": out, "pair": pair, "outcomes": pair and tuple(run(s, "") for s in pair), "complete": complete, "runs": run.runs, "host_s": run.host_s}
