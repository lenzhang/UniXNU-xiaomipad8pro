#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""List Objective-C method definitions in the supplied source files."""

import argparse
import re
from pathlib import Path


IDENTIFIER = re.compile(r"[^\W\d]\w*")
LEXEME = re.compile(
    r"""
    (?P<newline>\n)
    | (?P<space>[^\S\n]+|\\\n)
    | (?P<comment>//(?:\\\n|[^\n])*|/\*.*?(?:\*/|\Z))
    | (?P<literal>
          (?:u8|u|U|L)?R"(?P<delimiter>[^\\()\s]{0,16})\(.*?(?:\)(?P=delimiter)"|\Z)
          | (?:@|u8|u|U|L)?"(?:\\.|[^"\\\n])*"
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
        return enabled

    command, *arguments = directive
    if command in {"if", "ifdef", "ifndef"}:
        conditionals.append((enabled, True))
    elif command == "endif" and conditionals:
        return conditionals.pop()[0]
    elif command not in {"elif", "else"} or not conditionals:
        return enabled

    parent_enabled, can_fall_through = conditionals[-1]
    # Scan possible branches of unknown conditions without expanding macros.
    literal_test = command in {"if", "elif"}
    branch_is_false = literal_test and arguments == ["0"]
    branch_is_true = command == "else" or (literal_test and arguments == ["1"])
    conditionals[-1] = (parent_enabled, can_fall_through and not branch_is_true)
    return parent_enabled and can_fall_through and not branch_is_false


def tokenize(source):
    """Yield significant tokens with their original one-based line numbers."""
    line = 1
    at_line_start = True
    directive = None
    conditionals = []
    enabled = True
    for match in LEXEME.finditer(source):
        spelling = match[0]
        token_line = line
        line += spelling.count("\n")
        kind = match.lastgroup
        if kind == "newline":
            if directive is not None:
                enabled = update_conditionals(directive, conditionals, enabled)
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
                yield ("<literal>" if kind == "literal" else spelling), token_line
    yield "", line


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


def after_annotations(words, index):
    while IDENTIFIER.fullmatch(words[index]):
        if words[index + 1] == "(":
            index = after_group(words, index + 1)
        elif words[index] in METHOD_ANNOTATIONS and IDENTIFIER.fullmatch(words[index + 1]):
            index += 1
        else:
            break
    return index


def method_header(words, index):
    """Return the selector and opening brace of a method definition."""
    if words[index] == "(":
        index = after_group(words, index)
    index = after_annotations(words, index)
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
        index = after_annotations(words, index)
        if not IDENTIFIER.fullmatch(words[index]):
            return None
        index = after_annotations(words, index + 1)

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


def methods(source):
    words, lines = zip(*tokenize(source))
    class_name = None
    at_member_start = False
    index = 0
    while words[index]:
        word = words[index]
        if word == "@" and words[index + 1] == "implementation":
            index += 2
            if not IDENTIFIER.fullmatch(words[index]):
                continue
            class_name = words[index]
            index += 1
            if words[index] == "(":
                index = after_group(words, index)
            elif words[index] == ":" and IDENTIFIER.fullmatch(words[index + 1]):
                index += 2
            at_member_start = True
            continue

        if class_name:
            if word == "@" and words[index + 1] == "end":
                class_name = None
                index += 2
                continue
            if at_member_start and word in {"-", "+"}:
                header = method_header(words, index + 1)
                if header is not None:
                    selector, body = header
                    yield class_name, selector, "instance" if word == "-" else "class", lines[index]
                    index = after_group(words, body)
                    continue
            at_member_start = word in {"{", ";"}
            if word in GROUP_END:
                index = after_group(words, index)
                continue
        index += 1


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
