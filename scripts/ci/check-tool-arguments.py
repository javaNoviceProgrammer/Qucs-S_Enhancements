#!/usr/bin/env python3
"""Every argument a Claude tool reads is in its schema, and the other way round.

Qucs-S refuses a tool call with an argument its schema lacks (QucsControl::
unknownArguments), so an argument a handler reads but its schema leaves out
cannot be given at all: replace_component's 'records' and redo's 'to' were
lost that way. And one in the schema that nothing reads is taken and left
out without a word.

This reads qucs-s-26.1.1/qucs/qucscontrol*.cpp: the tools' schemas (kTools
and the two added in the constructor), call()'s dispatch from each tool to
its handler, and every key each handler reads - args.value(QLatin1String(
"k")), args.contains(...), a lambda's or a table's keys - following args
into the functions it is handed to. It also checks the objects inside an
argument whose schema describes them ("items" with "properties": a
set_schematic component, a wire, a trace, a batch call) against the
function that reads one.

    python3 scripts/ci/check-tool-arguments.py

Exits 1, and says which, when a tool and its schema disagree.
"""
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.join(HERE, "..", "..", "qucs-s-26.1.1", "qucs")
FILES = sorted(f for f in os.listdir(SOURCE) if re.fullmatch(r"qucscontrol(_\w+)?\.cpp", f))

# Read by call() or the machinery around it, not by a handler (add_diagram's
# 'document' by toDataDisplay(), before the handler).
AROUND = {"preview", "selection", "document"}
# Arguments a handler reads on purpose though its schema has them not
# (none), and schema fields no handler is expected to read, by tool.
NOT_READ = {
    # get_state's path is put in by a conversation pinned to a schematic.
    ("get_state", "path"),
}
# Read by a handler another tool shares, for that tool: get_netlist drops
# them (export_netlist writes the netlist, and whether over a file).
OTHERS = {("get_netlist", "save_as"), ("get_netlist", "replace"),
          # (and the map and numbering, which only get_netlist shows)
          ("export_netlist", "map"), ("export_netlist", "numbered"),
          # (undo's alone: redo refuses it, as its schema has it not)
          ("redo", "files"),
          # (set_subcircuit_parameters' list of those to take away, read by
          # changeParameters, which make_symbol shares: make_symbol refuses
          # it, as its schema has it not)
          ("make_symbol", "remove")}
# Nested objects: the argument whose items are read by a function, and that
# function's parameter.
NESTED = {
    ("set_schematic", "components"): ("componentLineOf", "o"),
    ("set_schematic", "wires"): ("wireLineOf", "o"),
    ("add_diagram", "traces"): ("addDiagram", "t"),
    ("batch", "calls"): ("next", "call"),
    ("delete", "traces"): ("remove", "t"),
    ("set_dialog", "set"): ("fillControls", "change"),
    ("set_ui", "set"): ("fillControls", "change"),
    ("tune", "knobs"): ("tuneKnobs", "knob"),
    ("tune", "targets"): ("tuneKnobs", "item"),
    ("tune", "hold"): ("readHolds", "item"),
    ("make_symbol", "parameters"): ("changeParameters", "o"),
    ("set_subcircuit_parameters", "parameters"): ("changeParameters", "o"),
    ("edit_text", "edits"): ("editText", "e"),
    ("receiver_budget", "stages"): ("stageSpec", "stage"),
    ("add_diagram", "panes"): ("applyPane", "pane"),
    ("edit_diagram", "panes"): ("applyPane", "pane"),
    ("add_diagram", "limits"): ("applyLimit", "limit"),
    ("edit_diagram", "limits"): ("applyLimit", "limit"),
    ("digitize_plot", "references"): ("readDigitizerReference", "item"),
    ("show_layout", "overlay"): ("sketchItemOf", "o"),
}

# A nested item's key read for another tool sharing the reader: set_ui's
# 'action' (a view's row), read by fillControls in set_ui's part only.
NESTED_OTHERS = {("set_dialog", "set", "action")}


def source():
    return {f: open(os.path.join(SOURCE, f), encoding="utf-8").read() for f in FILES}


def schemas(text):
    """Tool name -> (properties, additionalProperties, items' properties by argument)."""
    main = text["qucscontrol.cpp"]
    blocks = [main[main.index('kTools = R"JSON(') + len('kTools = R"JSON('):main.index(')JSON";')]]
    tools = json.loads(blocks[0])
    for m in re.finditer(r'fromJson\(R"JSON\((\{"name".*?)\)JSON"\)', main, re.S):
        tools.append(json.loads(m.group(1)))
    previewable = re.search(r"kPreviewable\[\] = \{([^}]*)\}", main).group(1)
    previewable = set(re.findall(r'"(\w+)"', previewable))
    out = {}
    for t in tools:
        schema = t["inputSchema"]
        props = set(schema.get("properties", {}))
        if t["name"] in previewable:
            props.add("preview")
        items = {}
        for k, v in schema.get("properties", {}).items():
            it = v.get("items") if isinstance(v, dict) else None
            # (Text or an object: the object's.)
            for alt in (it or {}).get("anyOf", []) if isinstance(it, dict) else []:
                if "properties" in alt:
                    it = alt
            if isinstance(it, dict) and "properties" in it:
                items[k] = (set(it["properties"]), it.get("additionalProperties", False))
        out[t["name"]] = (props, schema.get("additionalProperties", False), items)
    return out


def functions(text):
    """Function name -> list of (parameter names, body). Heads and braces are
    found with the comments and literals blanked (a "{" in a string is none),
    the bodies taken from the text as it is."""
    out = {}
    head = re.compile(r"^[\w:<>*&, ]*?\b(?:QucsControl::)?(\w+)\(([^;{}]*?)\)\s*(?:const\s*)?(?:->\s*[\w:<>]+\s*)?\{", re.M | re.S)
    for original in text.values():
        body_text = blanked(original)
        for m in head.finditer(body_text):
            name = m.group(1)
            if name in ("if", "for", "while", "switch", "catch", "return"):
                continue
            params = []
            depth = 0
            cur = ""
            for ch in m.group(2):
                if ch in "<([":
                    depth += 1
                elif ch in ">)]":
                    depth -= 1
                if ch == "," and depth == 0:
                    params.append(cur)
                    cur = ""
                else:
                    cur += ch
            if cur.strip():
                params.append(cur)
            names = []
            for p in params:
                p = p.split("=")[0].strip()
                w = re.findall(r"\w+", p)
                names.append(w[-1] if w else "")
            start = m.end() - 1
            depth, i = 0, start
            while i < len(body_text):
                if body_text[i] == "{":
                    depth += 1
                elif body_text[i] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            out.setdefault(name, []).append((names, original[start:i + 1]))
    return out


def keys_read(funcs, name, param, seen=None):
    """The keys function \a name reads of its parameter \a param, following it on."""
    seen = set() if seen is None else seen
    if (name, param) in seen:
        return set()
    seen.add((name, param))
    keys = set()
    for names, body in funcs.get(name, []):
        if param not in names:
            continue
        keys |= keys_in(funcs, body, param, seen)
    return keys


def keys_in(funcs, body, param, seen):
    keys = set()
    aliases = {param}
    # A copy: QJsonObject looking = args; - what it is given or loses
    # there is not the caller's.
    put = set()
    for m in re.finditer(r"QJsonObject (\w+) = %s;" % re.escape(param), body):
        aliases.add(m.group(1))
        put |= set(re.findall(r"\b%s\.(?:insert|remove)\(Q(?:Latin1String|StringLiteral)\(\"([^\"]+)\"\)" % re.escape(m.group(1)), body))
    for p in aliases:
        q = re.escape(p)
        keys |= set(re.findall(r"\b%s(?:\.value|\.contains|\.constFind|\.find|\.take)\(Q(?:Latin1String|StringLiteral)\(\"([^\"]+)\"\)" % q, body)) - (put if p != param else set())
        keys |= set(re.findall(r"\b%s\[Q(?:Latin1String|StringLiteral)\(\"([^\"]+)\"\)\]" % q, body))
        # A key held in a variable: a lambda's (given("from", ...)) or a
        # table's ({"x_axis", ...}, for (const char* other : {...})).
        for m in re.finditer(r"\b%s\.(?:value|contains)\(QLatin1String\((\w+)(?:\.(\w+))?\)\)" % q, body):
            var = m.group(2) or m.group(1)
            lam = re.search(r"(?:const )?auto (\w+) = \[[^\]]*\]\([^)]*\b%s\b[^)]*\)[^{]*\{[^}]*?%s" % (re.escape(m.group(1)), re.escape(m.group(0))), body, re.S)
            if lam:
                keys |= set(re.findall(r"\b%s\(\"(\w+)\"" % re.escape(lam.group(1)), body))
                continue
            loop = re.search(r"for \(const char\* %s : \{([^}]*)\}" % re.escape(m.group(1)), body)
            if loop:
                keys |= set(re.findall(r'"(\w+)"', loop.group(1)))
                continue
            table = re.search(r"const char\* %s;.*?\}\s*\w+\[\] = \{(.*?)\};" % re.escape(var), body, re.S)
            if table:
                keys |= set(re.findall(r'\{"(\w+)"', table.group(1)))
                continue
            print(f"  (a key read through {m.group(0)} not followed)")
        # Handed on: f(..., args, ...).
        for callee, args in calls(body):
            for i, a in enumerate(args):
                if a == p and callee in funcs:
                    sub = set()
                    for names, _ in funcs[callee]:
                        if i < len(names):
                            sub |= keys_read(funcs, callee, names[i], seen)
                    keys |= sub - (put if p != param else set())
    return keys


def calls(body):
    """Each call in \a body: its function's name and its arguments, read with
    the body's comments and literals blanked (a "(" or "," in a string is
    neither a bracket nor a cut)."""
    flat = blanked(body)
    for m in re.finditer(r"\b(\w+)\(", flat):
        depth, i = 1, m.end()
        while i < len(flat) and depth:
            if flat[i] in "([{":
                depth += 1
            elif flat[i] in ")]}":
                depth -= 1
            i += 1
        yield m.group(1), [a.strip() for a in split_args(flat[m.end():i - 1])]


RAW = re.compile(r'(?:u8|u|U|L)?R"([^()\\\s]{0,16})\(')


def blanked(s):
    """\a s with its comments and the insides of its string and character
    literals put as spaces, every position kept (and every line break)."""
    out = list(s)
    i, n = 0, len(s)

    def blank(a, b):
        for k in range(a, min(b, n)):
            if out[k] != "\n":
                out[k] = " "

    while i < n:
        word = i == 0 or not (s[i - 1].isalnum() or s[i - 1] == "_")
        raw = RAW.match(s, i) if word and s[i] in "uULR" else None
        if raw:
            # (from its delimiter and "(" to the last quote's)
            end = s.find(")" + raw.group(1) + '"', raw.end())
            end = n if end < 0 else end + len(raw.group(1)) + 1
            blank(s.index('"', i) + 1, end)
            i = end + 1
        elif s.startswith("//", i):
            end = s.find("\n", i)
            end = n if end < 0 else end
            blank(i, end)
            i = end
        elif s.startswith("/*", i):
            end = s.find("*/", i + 2)
            end = n if end < 0 else end + 2
            blank(i, end)
            i = end
        elif s[i] == '"' or (s[i] == "'" and not (i and s[i - 1].isdigit())):
            # (a "'" after a digit: 1'000's, no character)
            j = i + 1
            while j < n and s[j] != s[i] and s[j] != "\n":
                j += 2 if s[j] == "\\" else 1
            blank(i + 1, j)
            i = j + 1
        else:
            i += 1
    return "".join(out)


def split_args(s):
    """A call's arguments, cut at its top level's commas. A "<" opens a
    template's arguments only right after a name (QHash<QString, int>, not
    a < b, a << b or a <= b), and a ">" closes them only where one is open
    and it is not a "->". Where that reading goes wrong - a "<" left open
    (i<n), a bracket closing over one - the commas are taken again with no
    "<" or ">" a bracket, so that an argument handed on is still found."""
    out = cut(s, True)
    return out if out is not None else cut(s, False)


def cut(s, templates):
    out, stack, cur = [], [], ""
    pairs = {")": "(", "]": "[", "}": "{"}
    for i, ch in enumerate(s):
        prev = s[i - 1] if i else ""
        nxt = s[i + 1] if i + 1 < len(s) else ""
        if ch in "([{":
            stack.append(ch)
        elif ch in pairs:
            if stack and stack[-1] == pairs[ch]:
                stack.pop()
            elif templates:
                return None
            elif stack:
                stack.pop()
        elif templates and ch == "<" and (prev.isalnum() or prev == "_") and nxt not in "<=":
            stack.append("<")
        elif templates and ch == ">" and prev != "-" and stack and stack[-1] == "<":
            stack.pop()
        if ch == "," and not stack:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    out.append(cur)
    if templates and stack:
        return None
    return out


def self_test():
    """The reading checked on the calls and bodies likeliest to trip it up; a
    list of failures."""
    failed = []
    for given, want in [
        ("doc->name, args", ["doc->name", "args"]),
        ("a < b, args", ["a < b", "args"]),
        ("a < b, c > d, args", ["a < b", "c > d", "args"]),
        ("a > b, args", ["a > b", "args"]),
        ("a <= b, a >= b, args", ["a <= b", "a >= b", "args"]),
        ("a<=b, c>d, args", ["a<=b", "c>d", "args"]),
        ("x << 2, y >> 2, args", ["x << 2", "y >> 2", "args"]),
        ("i<n, args", ["i<n", "args"]),
        ("QHash<QString, int>(), args", ["QHash<QString, int>()", "args"]),
        ("QVector<QPair<int, int>>{}, args", ["QVector<QPair<int, int>>{}", "args"]),
        ("[&](const Item* it) { return it->x < 0; }, args", ["[&](const Item* it) { return it->x < 0; }", "args"]),
        ("g(a < b), args", ["g(a < b)", "args"]),
        ("f(a > b), QHash<int, int>(), args", ["f(a > b)", "QHash<int, int>()", "args"]),
        ("QHash<std::function<auto(int) -> int>, int>(), args", ["QHash<std::function<auto(int) -> int>, int>()", "args"]),
    ]:
        got = [a.strip() for a in split_args(given)]
        if got != want:
            failed.append(f"split_args({given!r}): {got}, not {want}")
    body = ('f(QStringLiteral("\\"(, "), args); // f(x, y)\n    g(doc->items(), /* (, */ args);\n'
            '    h(R"x(a, ")b)x", args);\n    k(1\'000, args);\n    m(QChar(\')\'), args);')
    got = {name: a for name, a in calls(body) if name in ("f", "g", "h", "k", "m")}
    if any(got.get(name, [None, None])[1:] != ["args"] for name in ("f", "g", "h", "k", "m")):
        failed.append(f"calls({body!r}): {got}")
    two = ('void a(const QJsonObject& args)\n{\n    s = QStringLiteral("{");\n}\n\n'
           'void b(const QJsonObject& args)\n{\n    args.value(QLatin1String("k"));\n}\n')
    funcs = functions({"two.cpp": two})
    got = (keys_read(funcs, "a", "args"), keys_read(funcs, "b", "args"))
    if got != (set(), {"k"}):
        failed.append(f"functions({two!r}): a reads {sorted(got[0])}, b {sorted(got[1])}, not [] and ['k']")
    funcs = {"helper": [(["doc", "o"], 'void helper(Doc* doc, const QJsonObject& o) { o.value(QLatin1String("k")); }')]}
    for body in ("helper(doc->item, args);", "helper(a < b, args);", "helper(i<n, args);"):
        got = keys_in(funcs, body, "args", set())
        if got != {"k"}:
            failed.append(f"keys_in({body!r}): {sorted(got)}, not ['k']")
    return failed


def dispatch(text):
    main = text["qucscontrol.cpp"]
    body = main[main.index("QJsonObject QucsControl::call("):]
    body = body[:body.index("\n}\n")]
    out = {}
    for m in re.finditer(r'tool == QLatin1String\("(\w+)"\)\) (?:return )?(\w+)\((\w*)', body):
        out.setdefault(m.group(1), (m.group(2), m.group(3)))
    # Each in a block of its own: get_netlist drops 'save_as' before the
    # handler they share (export_netlist writes it).
    out["get_netlist"] = ("getNetlist", "args")
    out["export_netlist"] = ("getNetlist", "args")
    return out


def main():
    failed = self_test()
    if failed:
        for f in failed:
            print(f"this script's own test: {f}")
        return 1
    text = source()
    tools = schemas(text)
    funcs = functions(text)
    handlers = dispatch(text)
    problems = []
    for tool, (props, open_ended, items) in sorted(tools.items()):
        if tool == "describe_tool":
            # Answered in call() itself: its 'name', and the 'arguments' a
            # call would be made with (how the guards would treat it).
            read = {"name", "arguments"}
        elif tool not in handlers:
            problems.append(f"{tool}: no handler found in call()")
            continue
        else:
            handler, arg = handlers[tool]
            read = keys_read(funcs, handler, "args") if arg == "args" else set()
        read -= AROUND
        # (A painting tool's fields are its type's, read by the painting.)
        if open_ended:
            continue
        for k in sorted(read - props):
            if (tool, k) not in NOT_READ and (tool, k) not in OTHERS:
                problems.append(f"{tool}: reads '{k}', which its schema lacks - a call with it is refused")
        for k in sorted(props - read - AROUND):
            if (tool, k) not in NOT_READ:
                problems.append(f"{tool}: its schema has '{k}', which nothing reads - given, it is left out without a word")
        for arg_name, (item_props, item_open) in items.items():
            where = NESTED.get((tool, arg_name))
            if where is None:
                problems.append(f"{tool}: '{arg_name}' describes its items, but this script does not know what reads them (NESTED)")
                continue
            nested = set()
            for _, body in funcs.get(where[0], []):
                nested |= keys_in(funcs, body, where[1], set())
            if not item_open:
                for k in sorted(nested - item_props):
                    if (tool, arg_name, k) in NESTED_OTHERS:
                        continue
                    problems.append(f"{tool}: a '{arg_name}' item's '{k}' is read but not in the item schema")
            for k in sorted(item_props - nested):
                problems.append(f"{tool}: a '{arg_name}' item's '{k}' is in the item schema but nothing reads it")
    for p in problems:
        print(p)
    print(f"{len(tools)} tools checked, {len(problems)} disagreements")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
