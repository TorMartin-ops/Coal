#!/usr/bin/env python3
"""Counts which shell commands and options agents actually send to a sandbox.

    agent_commands.py [--mini DIR] [--sweagent DIR] [--repo ROOT] [--json OUT] [--top N]

Sources (each optional, each counted separately and in total):

  --mini DIR      mini-SWE-agent trajectories (*.traj.json). mini-SWE-agent gives the model one tool, bash, so every
                  action is a real shell command line. Used: SWE-bench/experiments entry
                  evaluation/verified/20260901_mini-v2.4.2_gemini-3-5-flash, whose assets live in
                  https://github.com/john-b-yang/20260901_mini-v2.4.2_gemini-3-5-flash (trajs/, 441 SWE-bench Verified
                  episodes). One model, one agent scaffold, Python repositories only.
  --sweagent DIR  SWE-agent trajectories (*.traj, https://github.com/SWE-agent/SWE-agent trajectories/ and
                  tests/test_data/trajectories), the files tools/bench/agentbench/mix/derive_mix.py mined. Most actions
                  there are SWE-agent's own tools (open, edit, find_file), not shell; only shell lines count here.
  --repo ROOT     this repository: command strings passed to coal_run in tools/ and docs/ (tests, examples, guides).
                  These are written by Coal's developers, not by agents; they show what Coal itself expects to run.

Each command line is split into simple commands at | || && ; & newlines, $( ) and backquotes; heredoc bodies are
skipped. Leading assignments and wrappers (sudo, env, timeout N, time, nohup, xargs' command is counted as its own
command too) are stepped over. Options: short flag clusters are split (-rn -> -r -n) except for commands whose options
are words (find, python, java); --long=value counts as --long; a bare number option (-20) counts as -NUM.

The files are data: they are parsed as JSON only. Run with python3 -I. Standard library only.
"""
import argparse
import collections
import glob
import json
import os
import re
import sys

WRAPPERS = {"sudo", "nohup", "time", "command", "exec", "builtin", "nice"}
WORD_OPTIONS = {"find", "python", "python3", "java", "pytest", "go", "node", "pip", "pip3", "git", "npm", "cargo"}
SEPARATORS = re.compile(r"\|\||&&|[|;&\n()`]|\$\(")


def tokens(line):
    """Shell-ish tokenizer: yields words and separator tokens. Quotes are honoured, heredoc bodies dropped."""
    out, i, n = [], 0, len(line)
    heredocs = []
    word, has_word = [], False
    while i < n:
        c = line[i]
        if c == "\n" and heredocs:
            if has_word:
                out.append("".join(word))
                word, has_word = [], False
            out.append("\n")
            # skip heredoc bodies up to each delimiter line
            i += 1
            for delim in heredocs:
                while i < n:
                    j = line.find("\n", i)
                    j = n if j < 0 else j
                    if line[i:j].strip() == delim:
                        i = j + 1
                        break
                    i = j + 1
            heredocs = []
            continue
        if c in " \t":
            if has_word:
                out.append("".join(word))
                word, has_word = [], False
            i += 1
            continue
        if c == "\\" and i + 1 < n:
            word.append(line[i + 1])
            has_word = True
            i += 2
            continue
        if c in "'\"":
            j = i + 1
            while j < n and line[j] != c:
                j += 2 if c == '"' and line[j] == "\\" else 1
            word.append(line[i + 1:j])
            has_word = True
            i = j + 1
            continue
        if line.startswith("<<", i) and not line.startswith("<<<", i):
            if has_word:
                out.append("".join(word))
                word, has_word = [], False
            m = re.match(r"<<-?\s*(['\"]?)([A-Za-z_0-9]+)\1", line[i:])
            if m:
                heredocs.append(m.group(2))
                i += m.end()
                continue
        m = SEPARATORS.match(line, i)
        if m:
            if has_word:
                out.append("".join(word))
                word, has_word = [], False
            out.append(m.group(0))
            i = m.end()
            continue
        if c in "<>":
            # a redirection: drop it and its target
            if has_word and not "".join(word).isdigit():
                out.append("".join(word))
            word, has_word = [], False
            j = i
            while j < n and line[j] in "<>&|":
                j += 1
            while j < n and line[j] in " \t":
                j += 1
            k = j
            while k < n and line[k] not in " \t\n;|&)":
                k += 1
            i = k
            continue
        word.append(c)
        has_word = True
        i += 1
    if has_word:
        out.append("".join(word))
    return out


def simple_commands(line):
    cmd = []
    for t in tokens(line):
        if SEPARATORS.fullmatch(t):
            if cmd:
                yield cmd
            cmd = []
        else:
            cmd.append(t)
    if cmd:
        yield cmd


def name_and_args(words):
    i = 0
    while i < len(words):
        w = words[i]
        if re.match(r"^[A-Za-z_][A-Za-z_0-9]*=", w) or w in WRAPPERS:
            i += 1
        elif w == "env":
            i += 1
        elif w == "timeout":
            i += 1
            while i < len(words) and (words[i].startswith("-") or re.match(r"^\d", words[i])):
                i += 1
        elif w in ("then", "do", "else", "elif", "if", "while", "until", "!", "{", "}", "done", "fi"):
            i += 1
        else:
            break
    if i >= len(words):
        return None, []
    return os.path.basename(words[i]), words[i + 1:]


def sed_kind(args):
    """What a sed script asks for: the address and command forms agents use."""
    script = next((a for a in args if not a.startswith("-")), "")
    for i, a in enumerate(args):
        if a == "-e" and i + 1 < len(args):
            script = args[i + 1]
    if re.fullmatch(r"\d+(,\d+|,\$)?p", script):
        return "script:N,Mp"
    if re.match(r"^(\d+(,\d+)?|/[^/]*/)?s(.)", script):
        return "script:s///"
    if re.fullmatch(r"(\d+(,\d+)?|/.*/)d", script):
        return "script:addr d"
    if re.fullmatch(r"/.*/p", script):
        return "script:/re/p"
    if re.match(r"^\d+[aic]", script) or re.match(r"^/.*/[aic]", script):
        return "script:a/i/c"
    return "script:other"


def options(name, args):
    out = []
    if name == "git":
        sub = next((a for a in args if not a.startswith("-")), None)
        return ["sub:" + sub] if sub else []
    if name == "sed":
        out.append(sed_kind(args))
    for a in args:
        if a == "--":
            break
        if name in ("xargs", "timeout") and not a.startswith("-"):
            break
        if name == "find" and a in ("-exec", "-execdir", "-ok"):
            out.append(a + (" {} +" if "+" in args[args.index(a):] else " {} ;"))
            break
        if not a.startswith("-") or a == "-":
            continue
        if a.startswith("--"):
            out.append(a.split("=", 1)[0])
        elif re.fullmatch(r"-\d+", a):
            out.append("-NUM")
        elif name in WORD_OPTIONS:
            out.append(a)
        else:
            for ch in a[1:]:
                if not (ch.isalnum() or ch in "?@"):
                    break
                out.append("-" + ch)
                if ch in "neABCmfdkt" and name in ("grep", "head", "tail", "sed", "cut", "sort", "xargs", "tr") and \
                        a.index(ch) < len(a) - 1:
                    break       # the rest of the cluster is this option's argument (-n5, -A3, -d:)
    return out


def from_mini(d):
    for path in sorted(glob.glob(os.path.join(d, "*.traj.json"))):
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        for m in data.get("messages", []):
            for t in m.get("tool_calls") or []:
                try:
                    a = json.loads(t.get("function", {}).get("arguments", "{}"))
                except ValueError:
                    continue
                if isinstance(a, dict) and isinstance(a.get("command"), str):
                    yield a["command"]


SWE_TOOLS = {"open", "goto", "scroll_up", "scroll_down", "edit", "create", "find_file", "search_dir", "search_file",
             "submit", "str_replace_editor", "insert", "append", "decompile", "disassemble", "set_cursors"}


def from_sweagent(d):
    for root, _, names in sorted(os.walk(d)):
        for nm in sorted(names):
            if not nm.endswith(".traj"):
                continue
            with open(os.path.join(root, nm), encoding="utf-8") as f:
                data = json.load(f)
            for s in data.get("trajectory", []) if isinstance(data, dict) else []:
                a = s.get("action") if isinstance(s, dict) else None
                if isinstance(a, str) and a.strip() and a.split()[0] not in SWE_TOOLS and not a.split()[0].startswith(("connect_", "debug_", "exit")):
                    yield a


def from_repo(root):
    pat = re.compile(r"""coal_run["']?\s*,\s*(?:\{\s*["']command["']\s*:\s*|command\s*=\s*)(["'])((?:\\.|(?!\1).)*)\1""")
    for base in ("tools", "docs"):
        for d, _, names in os.walk(os.path.join(root, base)):
            if "/." in d or "__pycache__" in d:
                continue
            for nm in names:
                if not nm.endswith((".py", ".md", ".sh", ".txt", ".json")):
                    continue
                try:
                    text = open(os.path.join(d, nm), encoding="utf-8").read()
                except (OSError, UnicodeDecodeError):
                    continue
                for m in pat.finditer(text):
                    yield m.group(2).encode().decode("unicode_escape", "ignore")


def load_support(path):
    """{profile: {command: set(options) | "*"}}, builtins set."""
    with open(path) as f:
        d = json.load(f)
    builtins = set(d.get("_builtins", []))
    profiles = {}
    for name, spec in d["profiles"].items():
        p = {}
        for cmd, opts in spec.items():
            if cmd == "*":
                for c in opts:
                    p[c] = "*"
            elif opts is not None:
                p[cmd] = "*" if opts == "*" else set(opts)
        for b in builtins:
            p.setdefault(b, "*")
        profiles[name] = p
    return profiles


def supported(profile, name, opts):
    """1 if the profile runs this simple command with these options, else 0. python scripts run by an interpreter
    (name ending in .py) need python3."""
    if name.endswith(".py"):
        name = "python3"
    spec = profile.get(name)
    if spec is None:
        return 0
    if spec == "*":
        return 1
    return int(all(o in spec for o in opts))


def coverage(lines, profiles):
    """Per profile: share of command lines whose every simple command is supported."""
    total, ok = 0, collections.Counter()
    per_cmd = {p: collections.Counter() for p in profiles}
    for line in lines:
        cmds = []
        for words in simple_commands(line):
            name, args = name_and_args(words)
            if not name:
                continue
            cmds.append((name, options(name, args)))
        if not cmds:
            continue
        total += 1
        for p, prof in profiles.items():
            if all(supported(prof, n, o) for n, o in cmds):
                ok[p] += 1
    return total, ok


def count(lines):
    lines_n, cmds, opts, per_line = 0, collections.Counter(), collections.Counter(), collections.Counter()
    for line in lines:
        lines_n += 1
        seen = set()
        for words in simple_commands(line):
            name, args = name_and_args(words)
            if not name or not re.match(r"^[A-Za-z0-9_.\[/-]+$", name):
                continue
            cmds[name] += 1
            seen.add(name)
            for o in options(name, args):
                opts[(name, o)] += 1
            if name == "xargs":
                rest = [a for a in args if not a.startswith("-")]
                if rest:
                    cmds[os.path.basename(rest[0])] += 1
            if name == "find" and "-exec" in args:
                k = args.index("-exec")
                if k + 1 < len(args):
                    cmds[os.path.basename(args[k + 1])] += 1
        for s in seen:
            per_line[s] += 1
    return {"lines": lines_n, "commands": cmds, "options": opts, "lines_using": per_line}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--mini")
    ap.add_argument("--sweagent")
    ap.add_argument("--repo")
    ap.add_argument("--json")
    ap.add_argument("--top", type=int, default=60)
    ap.add_argument("--support", help="support.json: also print, per userland, which ranked rows and what share of "
                                      "command lines it runs")
    a = ap.parse_args()
    sources = {}
    if a.mini:
        sources["mini-swe-agent"] = count(from_mini(a.mini))
    if a.sweagent:
        sources["swe-agent"] = count(from_sweagent(a.sweagent))
    if a.repo:
        sources["coal-repo"] = count(from_repo(a.repo))
    total = {"lines": 0, "commands": collections.Counter(), "options": collections.Counter(), "lines_using": collections.Counter()}
    for s in sources.values():
        total["lines"] += s["lines"]
        for k in ("commands", "options", "lines_using"):
            total[k].update(s[k])
    for name, s in list(sources.items()) + [("total", total)]:
        print("== %s: %d command lines, %d simple commands" % (name, s["lines"], sum(s["commands"].values())))
        allc = sum(s["commands"].values()) or 1
        for c, k in s["commands"].most_common(a.top):
            print("  %-12s %6d  %5.1f%%  in %5.1f%% of lines" % (c, k, 100.0 * k / allc, 100.0 * s["lines_using"][c] / max(1, s["lines"])))
        print("  -- options")
        for (c, o), k in s["options"].most_common(a.top):
            print("  %-12s %-14s %6d" % (c, o, k))
    if a.support and a.mini:
        profiles = load_support(a.support)
        lines = list(from_mini(a.mini))
        nlines, ok = coverage(lines, profiles)
        print("== coverage of %d mini-swe-agent command lines (every simple command and option supported)" % nlines)
        for p in profiles:
            print("  %-16s %6d  %5.1f%%" % (p, ok[p], 100.0 * ok[p] / max(1, nlines)))
        nopy = [l for l in lines if not any(name_and_args(w)[0] in ("python", "python3", "pytest", "git", "pip")
                                            or (name_and_args(w)[0] or "").endswith(".py") for w in simple_commands(l))]
        total2, ok2 = coverage(nopy, profiles)
        print("== the same, lines without python, pytest, git, pip or a .py script (%d lines)" % total2)
        for p in profiles:
            print("  %-16s %6d  %5.1f%%" % (p, ok2[p], 100.0 * ok2[p] / max(1, total2)))
        s = sources["mini-swe-agent"]
        print("== ranked command+option rows (mini-swe-agent), supported by: %s" % ", ".join(profiles))
        rows = [((c, None), k) for c, k in s["commands"].most_common(a.top)] + list(s["options"].most_common(a.top))
        rows.sort(key=lambda r: -r[1])
        for (c, o), k in rows[:a.top]:
            marks = ["yes" if supported(profiles[p], c, [o] if o else []) else "no" for p in profiles]
            print("  %-12s %-16s %6d  %s" % (c, o or "(any)", k, "  ".join("%-4s" % m for m in marks)))
    if a.json:
        def ser(s):
            return {"lines": s["lines"], "commands": dict(s["commands"].most_common()),
                    "lines_using": dict(s["lines_using"].most_common()),
                    "options": {"%s %s" % k: v for k, v in s["options"].most_common()}}
        with open(a.json, "w") as f:
            json.dump({"schema": "agent-commands/1", "sources": {k: ser(v) for k, v in sources.items()}, "total": ser(total)},
                      f, indent=1, sort_keys=False)


if __name__ == "__main__":
    main()
