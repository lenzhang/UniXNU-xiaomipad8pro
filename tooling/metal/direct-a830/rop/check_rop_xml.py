#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares the raster-operand register table (test_rop.sh's --registers
output) with the Mesa register XML of the pinned revision. Reads the table
from stdin; the argument is a directory holding a6xx.xml, a6xx_enums.xml and
adreno_common.xml.

Rows:
  reg PATH OFFSET        PATH is REGISTER, ARRAY[i] or ARRAY[i].CHILD
  field PATH FIELD LOW HIGH
  radix PATH FIELD R     the fraction bits of a fixed-point field (FIELD - for the
                         register itself)
  enum TYPE NAME VALUE
  fmt NAME VALUE         a value of a6xx_format

A register matches when its `variants` covers A8XX, which is how the A8XX
slots are told from the A6XX-A7XX registers of the same name.
"""
import os
import sys
import xml.etree.ElementTree as ET


def local(element):
    return element.tag.rsplit("}", 1)[-1]


def number(text):
    return int(text, 16) if text.lower().startswith("0x") else int(text)


def rank(name):
    return {"AXX": 0, "A2XX": 1, "A3XX": 2, "A4XX": 3, "A5XX": 4, "A6XX": 5, "A7XX": 6,
            "A8XX": 7}.get(name, -1)


def covers_a8xx(variants):
    """True when the variants attribute includes the first A8XX generation."""
    if not variants:
        return True
    for token in variants.split(","):
        token = token.strip()
        if "-" in token:
            low, high = token.split("-", 1)
            if low and rank(low) > rank("A8XX"):
                continue
            if high and rank(high) < rank("A8XX"):
                continue
            return True
        if token == "A8XX":
            return True
    return False


def named(xml, tag):
    return {} if xml is None else {
        element.get("name"): element for element in xml.iter() if local(element) == tag
        and element.get("name")}


def number_value(text):
    text = text.strip()
    if text.lower().startswith("0x"):
        return int(text, 16)
    if text.startswith("~"):            # "~0" style masks appear in the enums
        return int(text[1:], 0)
    return int(text, 0)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    directory = sys.argv[1]
    roots = []
    for name in ("a6xx.xml", "a6xx_enums.xml", "adreno_common.xml"):
        roots.append(ET.parse(os.path.join(directory, name)).getroot())

    registers = []      # every reg32 and array element, with their parents
    bitsets = {}
    enums = {}
    for root in roots:
        for element in root.iter():
            tag = local(element)
            if tag == "reg32":
                registers.append(element)
            elif tag == "array":
                registers.append(element)
            elif tag == "bitset":
                bitsets[element.get("name")] = element
            elif tag == "enum":
                enums[element.get("name")] = element

    def find_register(path):
        parts = path.split(".")
        head, rest = parts[0], parts[1:]
        index = 0
        if head.endswith("]") and "[" in head:
            head, _, tail = head[:-1].partition("[")
            index = int(tail)
        matches = [element for element in registers if element.get("name") == head
                   and covers_a8xx(element.get("variants"))]
        if not matches:
            return None, None, "no A8XX register named %s" % head
        if len(matches) > 1 and local(matches[0]) != "array":
            return None, None, "%d A8XX registers named %s" % (len(matches), head)
        if local(matches[0]) == "array":
            array = matches[0]
            offset = number(array.get("offset")) + index * int(array.get("stride") or "1", 0)
            children = [child for child in array if local(child) == "reg32"
                        and covers_a8xx(child.get("variants"))]
            if rest:
                children = [child for child in children if child.get("name") == rest[0]]
            if len(children) != 1:
                return None, None, "array %s has %d children named %s" % (
                    head, len(children), rest[:1])
            return children[0], offset + int(children[0].get("offset") or "0", 0), None
        if rest:
            return None, None, "%s is not an array" % head
        return matches[0], number(matches[0].get("offset")), None

    def find_field(register, field):
        for child in register:
            if local(child) == "bitfield" and child.get("name") == field:
                return child
        bitset = bitsets.get(register.get("type") or "")
        if bitset is not None:
            for child in bitset:
                if local(child) == "bitfield" and child.get("name") == field:
                    return child
        return None

    def enum_value(name, value_name):
        enum = enums.get(name)
        if enum is None:
            return None
        for child in enum:
            if local(child) == "value" and child.get("name") == value_name:
                return number_value(child.get("value"))
        return None

    rows = 0
    for line in sys.stdin:
        parts = line.split()
        if not parts:
            continue
        kind = parts[0]
        if kind == "reg":
            register, offset, problem = find_register(parts[1])
            got = None if problem else offset
            want = number(parts[2])
        elif kind == "field":
            register, _, problem = find_register(parts[1])
            field = None if problem else find_field(register, parts[2])
            if field is None:
                got = None
            elif field.get("pos") is not None:
                got = (number(field.get("pos")), number(field.get("pos")))
            else:
                got = (number(field.get("low")), number(field.get("high")))
            want = (number(parts[3]), number(parts[4]))
        elif kind == "radix":
            register, _, problem = find_register(parts[1])
            field = None if problem else (register if parts[2] == "-" else find_field(register, parts[2]))
            got = None if field is None or field.get("radix") is None else number(field.get("radix"))
            want = number(parts[3])
        elif kind == "enum":
            got = enum_value(parts[1], parts[2])
            want = number(parts[3])
        elif kind == "fmt":
            got = enum_value("a6xx_format", parts[1])
            want = number(parts[2])
        else:
            print("unknown row " + line.strip())
            return 1
        if got != want:
            print("%s %s: table says %s, XML says %s%s" % (
                kind, " ".join(parts[1:-1]), parts[-1], got, " (" + problem + ")" if problem else ""))
            return 1
        rows += 1
    print("%d rows match the Mesa register XML" % rows)
    return 0


if __name__ == "__main__":
    sys.exit(main())
