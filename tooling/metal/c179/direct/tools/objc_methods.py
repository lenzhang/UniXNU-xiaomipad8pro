#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""List Objective-C method definitions in the supplied source files."""

import argparse
import re
from bisect import bisect_right
from pathlib import Path
from typing import NamedTuple, Optional


IDENTIFIER = re.compile(r"[^\W\d]\w*")
LEXEME = re.compile(
    r"""
    (?P<newline>\n)
    | (?P<space>[^\S\n]+)
    | (?P<comment>//[^\n]*|/\*.*?(?:\*/|\Z))
    | (?P<raw>(?:u8|u|U|L)?R"(?P<delimiter>[^\\()\s]{0,16})\()
    | (?P<literal>
          (?:@|u8|u|U|L)?"(?:\\.|[^"\\\n])*"
          | (?:u8|u|U|L)?'(?:\\.|[^'\\\n])*'
      )
    | [^\W\d]\w*
    | [0-9](?:[\w.]|'(?=\w))*
    | \.\.\.
    | .
    """,
    re.VERBOSE | re.DOTALL,
)
GROUP_END = {"(": ")", "[": "]", "{": "}"}
METHOD_ANNOTATIONS = {
    "NS_CONSUMED", "NS_RETURNS_AUTORELEASED", "NS_RETURNS_NOT_RETAINED", "NS_RETURNS_RETAINED",
}


def update_conditionals(directive, conditionals, enabled):
    if not directive:
        return enabled, None

    command, *arguments = directive
    if command in {"if", "ifdef", "ifndef"}:
        conditionals.append((enabled, True))
        boundary = "if"
    elif command == "endif" and conditionals:
        parent_enabled, can_fall_through = conditionals.pop()
        return parent_enabled, ("endif", can_fall_through) if parent_enabled else None
    elif command not in {"elif", "else"} or not conditionals:
        return enabled, None
    else:
        boundary = "alternative"

    parent_enabled, can_fall_through = conditionals[-1]
    # Scan possible branches of unknown conditions without expanding macros.
    literal = None
    if command in {"if", "elif"}:
        start, end = 0, len(arguments)
        while end - start >= 3 and arguments[start] == "(" and arguments[end - 1] == ")":
            start += 1
            end -= 1
        if end - start == 1:
            literal = arguments[start]
    branch_is_true = command == "else" or literal == "1"
    conditionals[-1] = (parent_enabled, can_fall_through and not branch_is_true)
    enabled = parent_enabled and can_fall_through and literal != "0"
    return enabled, (boundary, enabled) if parent_enabled else None


def splice_lines(source):
    """Remove line splices and record the offsets before and after removal."""
    parts = []
    splices, physical_ends = [], []
    start = offset = 0
    for match in re.finditer(r"\\\r?\n", source):
        part = source[start:match.start()]
        parts.append(part)
        offset += len(part)
        start = match.end()
        splices.append(offset)
        physical_ends.append(start)
    parts.append(source[start:])
    return "".join(parts), splices, physical_ends


def tokenize(source):
    """Collect tokens, their original lines, and conditional and annotation metadata."""
    physical_source = source
    source, splices, physical_ends = splice_lines(physical_source)
    words, lines = [], []
    boundaries = {}
    attribute_macros, annotation_tokens = set(), set()
    line = 1
    at_line_start = True
    directive = None
    conditionals = []
    enabled = True
    offset = 0
    while offset < len(source):
        match = LEXEME.match(source, offset)
        offset = match.end()
        kind = match.lastgroup
        if kind == "raw":
            # Splices inside a C++ raw string are retained, so search for its
            # closing delimiter in the original source.
            splice = bisect_right(splices, offset) - 1
            removed = physical_ends[splice] - splices[splice] if splice >= 0 else 0
            delimiter = ")" + match["delimiter"] + '"'
            closing = physical_source.find(delimiter, offset + removed)
            if closing == -1:
                offset = len(source)
            else:
                physical_end = closing + len(delimiter)
                splice = bisect_right(physical_ends, physical_end) - 1
                removed = physical_ends[splice] - splices[splice] if splice >= 0 else 0
                offset = physical_end - removed
            kind = "literal"
        spelling = source[match.start():offset]
        token_line = line
        line += spelling.count("\n")
        if kind == "newline":
            if directive is not None:
                if enabled and len(directive) >= 2:
                    command, name = directive[:2]
                    if command == "define" and directive[2:4] == ["__attribute__", "("]:
                        attribute_macros.add(name)
                    elif command in {"define", "undef"}:
                        attribute_macros.discard(name)
                enabled, boundary = update_conditionals(directive, conditionals, enabled)
                if boundary is not None:
                    boundaries.setdefault(len(words), []).append(boundary)
                directive = None
            at_line_start = True
        elif kind in {"space", "comment"}:
            continue
        elif directive is not None:
            directive.append(spelling)
        elif at_line_start and spelling == "#":
            directive = []
        else:
            at_line_start = False
            if enabled:
                if spelling in attribute_macros or spelling in METHOD_ANNOTATIONS:
                    annotation_tokens.add(len(words))
                words.append("<literal>" if kind == "literal" else spelling)
                lines.append(token_line + bisect_right(splices, match.start()))
    words.append("")
    return words, lines, boundaries, annotation_tokens


def after_group(words, start):
    opening = words[start]
    closing = GROUP_END[opening]
    depth = 1
    for index in range(start + 1, len(words) - 1):
        if words[index] == opening:
            depth += 1
        elif words[index] == closing:
            depth -= 1
            if depth == 0:
                return index + 1
    return len(words) - 1


def after_annotations(words, index, annotation_tokens):
    while IDENTIFIER.fullmatch(words[index]):
        if words[index + 1] == "(":
            index = after_group(words, index + 1)
        elif index in annotation_tokens and IDENTIFIER.fullmatch(words[index + 1]):
            index += 1
        else:
            break
    return index


def method_header(words, index, annotation_tokens):
    """Return the selector and opening brace of a method definition."""
    if words[index] == "(":
        index = after_group(words, index)
    index = after_annotations(words, index, annotation_tokens)
    name = ""
    if IDENTIFIER.fullmatch(words[index]):
        name = words[index]
        index += 1

    parts = []
    while words[index] == ":":
        parts.append(name + ":")
        index += 1
        if words[index] == "(":
            index = after_group(words, index)
        index = after_annotations(words, index, annotation_tokens)
        if not IDENTIFIER.fullmatch(words[index]):
            return None
        index = after_annotations(words, index + 1, annotation_tokens)

        name = ""
        if IDENTIFIER.fullmatch(words[index]) and words[index + 1] == ":":
            name = words[index]
            index += 1

    selector = "".join(parts) if parts else name
    if not selector:
        return None

    # Attributes and annotation macros can follow the signature. Their
    # arguments can contain punctuation that resembles a selector or body.
    while True:
        word = words[index]
        if word in {"(", "["}:
            index = after_group(words, index)
        elif IDENTIFIER.fullmatch(word) or word in {",", "..."}:
            index += 1
        else:
            break
    if words[index] == ";" and words[index + 1] == "{":
        index += 1
    if words[index] == "{":
        return selector, index
    return None


class ScanState(NamedTuple):
    class_name: Optional[str] = None
    at_member_start: bool = False
    brace_depth: int = 0
    skip_until: int = 0


def scan_token(words, index, annotation_tokens, state):
    if index < state.skip_until:
        return state, None
    if state.skip_until:
        state = state._replace(skip_until=0)

    word = words[index]
    class_name = state.class_name
    if state.brace_depth:
        depth = state.brace_depth + (word == "{") - (word == "}")
        return ScanState(class_name, True, brace_depth=depth), None

    if word == "@" and words[index + 1] == "implementation":
        end = index + 2
        if not IDENTIFIER.fullmatch(words[end]):
            return state._replace(skip_until=end), None
        class_name = words[end]
        end += 1
        if words[end] == "(":
            end = after_group(words, end)
        elif words[end] == ":" and IDENTIFIER.fullmatch(words[end + 1]):
            end += 2
        return ScanState(class_name, True, skip_until=end), None

    if class_name is None:
        return state, None
    if word == "@" and words[index + 1] == "end":
        return ScanState(skip_until=index + 2), None
    if word == "_Pragma" and words[index + 1] == "(":
        return state._replace(skip_until=after_group(words, index + 1)), None
    if state.at_member_start and word in {"-", "+"}:
        header = method_header(words, index + 1, annotation_tokens)
        if header is not None:
            selector, body = header
            kind = "instance" if word == "-" else "class"
            return ScanState(class_name, True, skip_until=body), (class_name, selector, kind)
    if word == "{":
        return ScanState(class_name, True, brace_depth=1), None
    if word in GROUP_END:
        return ScanState(class_name, skip_until=after_group(words, index)), None
    return ScanState(class_name, at_member_start=(word == ";")), None


def methods(source):
    words, lines, boundaries, annotation_tokens = tokenize(source)
    states = {ScanState()}
    conditionals = []
    for index, line in enumerate(lines):
        for boundary, option in boundaries.get(index, ()):
            if boundary == "if":
                conditionals.append((states, set()))
                if not option:
                    states = set()
                continue
            start, ends = conditionals[-1]
            ends.update(states)
            if boundary == "endif":
                conditionals.pop()
                if option:  # A path may skip every branch.
                    ends.update(start)
                states = ends
            else:
                states = start if option else set()

        # Identical states converge after a conditional, including branches
        # whose open bodies are closed by the same brace after the #endif.
        next_states = set()
        found = set()
        for state in states:
            next_state, method = scan_token(words, index, annotation_tokens, state)
            next_states.add(next_state)
            if method is not None and method not in found:
                found.add(method)
                yield (*method, line)
        states = next_states


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", metavar="FILE", nargs="+")
    args = parser.parse_args()

    rows = []
    for filename in args.files:
        try:
            source = Path(filename).read_text(encoding="utf-8")
        except (OSError, UnicodeError) as error:
            parser.error(f"{filename}: {error}")
        for class_name, selector, kind, line in methods(source):
            rows.append((class_name, selector, kind, f"{filename}:{line}"))

    for row in sorted(rows, key=lambda row: row[:2]):
        print(*row, sep="\t")


if __name__ == "__main__":
    main()
