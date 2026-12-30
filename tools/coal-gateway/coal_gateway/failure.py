"""What a test run says about its failures: which tests failed, with which messages. cause.py compares two runs by it.

    read(output)                 -> [Failure], from pytest, unittest, a Python traceback, TAP, Go or a compiler; empty when nothing is known
    signature(output, level)     -> what two runs must have in common: "messages", "names", or "masked" (numbers, versions and test names removed)
    vague(output)                -> why these messages do not tell this failure from another one; empty when they do

A message can be missing (--tb=no), cut (pytest's summary line) or say nothing ("False is not true"): two bugs then look the same. The
comparison takes what there is, and vague() says that it was not enough."""
import re
from dataclasses import dataclass, field

ADDRESS = re.compile(r"0x[0-9a-fA-F]+")
RULE = re.compile(r"=+ (.+?) =+")                                       # pytest's "=== FAILURES ==="
TITLE = re.compile(r"_+ (?!_)(.+?) _+")                                 # "____ test_x ____", not the "_ _ _" between the frames of a traceback
SUMMARY = re.compile(r"(FAILED|ERROR) ([^\s(].*?)(?: - (.*))?")
UNITTEST = re.compile(r"(?:FAIL|ERROR): .+")
PLAIN = re.compile(r"(not ok .+|--- FAIL: \S+).*")                      # TAP, Go
COMPILER = re.compile(r"\S+?:\d+(?::\d+)?: ((?:fatal )?error: .*)")
ERROR = re.compile(r"([A-Za-z_][\w.]*(?:Error|Exception|Exit|Interrupt|Warning|StopIteration|Failed))(?:: (.*))?")
ANY_ERROR = re.compile(r"([A-Za-z_][\w.]*)(?:: (.*))?")                 # after "E   ", or at the end of a traceback, any class may stand
FRAME = re.compile(r'  File ".+", line \d+(?:, in .+)?')
SHORT_FRAME = re.compile(r"\S.*:\d+: in .+")                            # --tb=short
ONE_LINE = re.compile(r"\S.*?:\d+: (\w[\w.]*(?:: .*)?)")                # --tb=line
SAID_NOTHING = r"(?:False|True|None|0|1|\[\]|\{\}|\(\)|''|\"\")"
NOTHING = re.compile(r"(?:assert )?(?:not )?(?:%s|unexpectedly None)(?: (?:is not|is|!=|==) (?:%s|true|false))?(?: : .*)?" % (SAID_NOTHING, SAID_NOTHING))
NAMES_ERROR = re.compile(r"\w(?:Error|Exception)\b\W+\w")
VERSION = re.compile(r"\bv?\d+(?:\.\d+)+\w*")
NUMBER = re.compile(r"\d+")


@dataclass
class Failure:
    test: str = ""                      # "" when the output names no test
    messages: list = field(default_factory=list)
    code: list = field(default_factory=list)            # the source lines of the traceback, the innermost last
    cut: bool = False                   # the message is there in part

    def kind(self):
        """The name of the error class, "" when it is not known."""
        m = ANY_ERROR.fullmatch(self.messages[0]) if self.messages else None
        return m.group(1).split(".")[-1] if m and not self.messages[0].startswith("assert") else "AssertionError" if self.messages else ""

    def text(self):
        """The first message without the class."""
        first = self.messages[0] if self.messages else ""
        m = ANY_ERROR.fullmatch(first)
        return first if m is None or first.startswith("assert") else m.group(2) or ""

    def bare(self):
        """No message, or one that hides the values: "False is not true"."""
        return bool(self.messages) and (not self.text() or NOTHING.fullmatch(self.text()) is not None or
                                        any(m.startswith("assert ") and NOTHING.fullmatch(m) for m in self.messages))

    def asserts(self):
        return "Assert" in self.kind()


def _body(lines):
    """Messages and source lines of one traceback (pytest's four styles, or Python's own)."""
    messages, code, native = [], [], None
    for i, line in enumerate(lines):
        if re.match(r"-+ Captured ", line):
            break
        after = lines[i + 1].strip() if i + 1 < len(lines) else ""
        if line.startswith("E  ") or line == "E":
            text = line[1:].strip()
            if text and not re.match(r"\+ +(?:where|and) ", text):
                messages.append(text)
        elif line.startswith(">"):
            code.append(line[1:].strip())
        elif FRAME.fullmatch(line) or SHORT_FRAME.fullmatch(line):
            if after and not FRAME.fullmatch(lines[i + 1]):
                code.append(after)
            native = native if SHORT_FRAME.fullmatch(line) else i
    if not messages and native is not None:                 # everything after the last indented frame
        rest = lines[native + 1:]
        while rest and (rest[0].startswith("    ") or not rest[0].strip()):
            rest = rest[1:]
        for line in rest:
            if re.match(r"-+ Captured |Std(?:out|err):$", line):
                break
            if line.strip() and not re.match(r" *\+ +(?:where|and) ", line):
                messages.append(line.strip())
    return messages, code


def _pytest(lines):
    tests, sections, loose, title, part, body = [], [], [], None, None, []
    for line in lines + ["=== end ==="]:
        rule = RULE.fullmatch(line)
        head = TITLE.fullmatch(line) if part in ("FAILURES", "ERRORS") else None
        if rule or head:
            if title is not None:
                sections.append((title, body))
            if rule:
                part, title = rule.group(1), None
            else:
                title, body = head.group(1), []
            continue
        if title is not None:
            body.append(line)
        elif part in ("FAILURES", "ERRORS"):                # --tb=line: no titles
            m = ONE_LINE.fullmatch(line)
            if m:
                loose.append(m.group(1))
        m = SUMMARY.fullmatch(line)
        if m and title is None:
            tests.append(m.groups())
    out, used = [], set()
    for word, name, text in tests:
        path, _, inner = name.partition("::")
        inner = inner.replace("::", ".")
        titles = ("ERROR at setup of " + inner, "ERROR at teardown of " + inner) if word == "ERROR" and inner else ("ERROR collecting " + path,) if word == "ERROR" else (inner,)
        f = Failure(name)
        for t, body in sections:
            if t in titles:
                used.add(t)
                messages, code = _body(body)
                f.messages += messages
                f.code += code
        if not f.messages and text:
            f.messages, f.cut = [text], text.endswith("...")
        elif len(f.messages) == 1 and "..." in f.messages[0]:
            f.cut = True                                    # a long value that pytest shortened, without the lines that say where it differs
        out.append(f)
    rest = [Failure(t, *_body(body)) for t, body in sections if t not in used]
    empty = [f for f in out if not f.messages]
    if loose and len(loose) == len([f for f in out if not f.code]):                # the same order as in the summary
        for f, message in zip([f for f in out if not f.code], loose):
            f.messages, f.cut = [message], "..." in message
    elif loose and empty:
        rest += [Failure("", [m]) for m in loose]
    return out + rest


def _unittest(lines):
    starts = [i for i, line in enumerate(lines) if UNITTEST.fullmatch(line) and i and re.fullmatch("={20,}", lines[i - 1])]
    out = []
    for i in starts:
        body = []
        for k in range(i + 2, len(lines)):
            if re.fullmatch("={20,}", lines[k]) or re.fullmatch("-{20,}", lines[k]) and k + 1 < len(lines) and lines[k + 1].startswith("Ran "):
                break
            body.append(lines[k])
        out.append(Failure(lines[i], *_body(body)))
    return out


def _script(lines):
    """Tracebacks, and lines that look like an error, of a program that is no test runner."""
    out, i = [], 0
    while i < len(lines):
        line = lines[i]
        if line == "Traceback (most recent call last):":
            k = i + 1
            while k < len(lines) and (lines[k].startswith(" ") or not lines[k]):
                k += 1
            messages, code = _body(lines[i:k + 1])
            out.append(Failure("", messages[:1], code))
            i = k + 1
            continue
        for form in (UNITTEST, PLAIN, COMPILER, ERROR):
            m = form.fullmatch(line)
            if m:
                out.append(Failure(m.group(1)) if form is PLAIN else Failure(line) if form is UNITTEST else Failure("", [m.group(1) if form is COMPILER else line]))
                break
        i += 1
    return out


def read(output):
    lines = [line.rstrip() for line in ADDRESS.sub("0x", output).split("\n")]
    if any(RULE.fullmatch(line) for line in lines) or any(SUMMARY.fullmatch(line) for line in lines):
        found = _pytest(lines)
        if found:
            return found
    return _unittest(lines) or _script(lines)


def _masked(text):
    return NUMBER.sub("#", VERSION.sub("#", text))


def moving(output, again):
    """Tests whose messages differ between two runs that differ only in their random numbers: {test: the lines of the message that stay}. None when more differs
    than numbers in messages."""
    a, b = read(output), read(again)
    if [(f.test, f.kind(), [NUMBER.sub("#", m) for m in f.messages]) for f in a] != [(f.test, f.kind(), [NUMBER.sub("#", m) for m in f.messages]) for f in b]:
        return None
    return {x.test: [m for m, n in zip(x.messages, y.messages) if m == n] for x, y in zip(a, b) if x.messages != y.messages}


def signature(output, level="messages", moves=()):
    """A sorted tuple with one entry per failure. A bare message is joined by the source line that raised it, where the output shows it.
    moves: from moving(); the messages of these tests are taken without numbers."""
    out = []
    for f in read(output):
        if level == "names":
            out.append((f.test, f.kind()))
            continue
        says = tuple(f.messages) + (("at: " + f.code[-1],) if f.bare() and f.code else ())
        if level == "masked":                               # the numbers of an assertion are its values, not its wording
            out.append(("a test" if f.test else "", f.kind()) + (says if f.asserts() else tuple(_masked(m) for m in says)))
        else:
            out.append((f.test,) + (tuple(NUMBER.sub("#", m) for m in says) if f.test in moves else says))
    return tuple(sorted(out))


def vague(output, other=None, moves=()):
    """Why the messages of this output are no evidence that another run with the same signature has the same failure: [text]. `other`: that run.
    moves: from moving(); such a message is evidence when a line of it that stays names an error."""
    failures = read(output)
    if not failures:
        return ["no message of a failure was found in the output"]
    paths = {}
    for f in read(other) if other is not None else ():
        paths.setdefault(f.test, []).append(f.code)
    groups = {}
    for f in failures:
        why = None
        if not f.messages:
            why = "the output has no message for it"
        elif f.test in moves and not any(NAMES_ERROR.search(m) for m in moves[f.test]):
            why = "its message moves with the random numbers"
        elif f.cut:
            why = "its message is cut"
        elif f.bare() and f.asserts():
            why = "its message hides the values (%s)" % f.messages[0][:60]
        elif f.bare() and not f.code:
            why = "its message is only %s" % f.messages[0][:60]
        elif f.bare() and other is not None and f.code not in paths.get(f.test, []):
            why = "its message is only %s, and the code led there on another way" % f.messages[0][:60]
        if why:
            groups.setdefault(why, []).append(f.test or "a failure")
    return ["%s%s: %s" % (names[0], " and %d more" % (len(names) - 1) if len(names) > 1 else "", why) for why, names in groups.items()]


def brief(entry):
    """One entry of a signature for a reader."""
    return " - ".join(x for x in (entry[0], entry[1] if len(entry) > 1 else "") if x)
