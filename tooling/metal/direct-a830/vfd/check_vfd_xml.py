#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares the vertex fetch table (test_vfd.sh's --table output) with the
register XML of the pinned Mesa revision: adreno_pm4.xml, a6xx.xml,
a6xx_enums.xml and adreno_common.xml in the directory given as the argument.
Reads the table from stdin. Every definition it uses must apply to A8XX."""
import sys
import xml.etree.ElementTree as ET

ORDER = ["A2XX", "A3XX", "A4XX", "A5XX", "A6XX", "A7XX", "A8XX"]


def local(element):
    """Tag without its namespace: the XML carries a default namespace."""
    return element.tag.rsplit("}", 1)[-1]


def covers(variants):
    """A freedreno variants list: does one of its ranges hold A8XX?"""
    for token in (variants or "").split(","):
        token = token.strip()
        if "-" in token[1:]:
            first, last = token.split("-", 1)
            low = ORDER.index(first)
            high = ORDER.index(last) if last else len(ORDER) - 1
            if low <= ORDER.index("A8XX") <= high:
                return True
        elif token == "A8XX":
            return True
    return not (variants or "").strip()


class Tree:
    def __init__(self, path):
        self.root = ET.parse(path).getroot()
        self.parents = {}
        for parent in self.root.iter():
            for child in parent:
                self.parents[child] = parent

    def applies(self, element):
        while element is not None:
            if not covers(element.get("variants")):
                return False
            element = self.parents.get(element)
        return True

    def named(self, name, kinds):
        return [element for element in self.root.iter()
                if local(element) in kinds and element.get("name") == name
                and self.applies(element)]

    def word_of(self, owner, name):
        """A packet domain: the register word that holds a bitfield of this name."""
        for owner_element in self.named(owner, ("domain",)):
            for child in owner_element.iter():
                if local(child) not in ("reg32", "reg64") or not self.applies(child):
                    continue
                if any(local(inner) == "bitfield" and inner.get("name") == name
                       for inner in child.iter()):
                    return int(child.get("offset"), 0)
        return None

    def bitfield(self, owner, name, attribute):
        """A bitfield of a register, an array or a bitset: one of its attributes.
        A child register of an array answers for its own width."""
        for owner_element in self.named(owner, ("reg32", "reg64", "array", "bitset", "domain")):
            for child in owner_element.iter():
                if (local(child) == "bitfield" and child.get("name") == name
                        and self.applies(child)):
                    return int(child.get(attribute) or child.get("low"), 0)
        for owner_element in self.named(owner, ("array",)):
            for child in owner_element.iter():
                if (local(child) in ("reg32", "reg64") and child.get("name") == name
                        and self.applies(child) and child.get(attribute) is not None):
                    return int(child.get(attribute), 0)
        return None

    def child_register(self, owner, name):
        """The offset of a child register of an array or of a packet domain."""
        for owner_element in self.named(owner, ("array", "domain")):
            for child in owner_element.iter():
                if (local(child) in ("reg32", "reg64") and child.get("name") == name
                        and self.applies(child)):
                    return int(child.get("offset"), 0)
        return None


def main():
    trees = [Tree(f"{sys.argv[1]}/{name}") for name in
             ("adreno_pm4.xml", "a6xx.xml", "a6xx_enums.xml", "adreno_common.xml")]

    def first(function, *arguments):
        for tree in trees:
            got = function(tree, *arguments)
            if got is not None:
                return got
        return None

    def register(tree, name):
        found = tree.named(name, ("reg32", "reg64", "array"))
        return int(found[0].get("offset"), 0) if found else None

    def value(tree, enum, name):
        for element in tree.named(enum, ("enum",)):
            for entry in element:
                if local(entry) == "value" and entry.get("name") == name:
                    return int(entry.get("value"), 0)
        return None

    rows = 0
    for line in sys.stdin:
        words = line.split()
        if not words:
            continue
        kind, want = words[0], int(words[-1], 0)
        got = None
        if kind == "value":
            got = first(value, words[1], words[2])
        elif kind == "fmt":
            got = first(value, "a6xx_format", words[2])
        elif kind == "reg":
            got = first(register, words[1])
        elif kind in ("bit", "high"):
            got = first(Tree.bitfield, words[1], words[2], "pos" if kind == "bit" else "high")
        elif kind in ("member", "regoffset"):
            got = first(Tree.child_register, words[1], words[2])
        elif kind == "fieldoffset":
            got = first(Tree.word_of, words[1], words[2])
        else:
            print(f"{kind}: unknown row")
            return 1
        if got != want:
            print(f"{' '.join(words[:-1])}: table says {want}, XML says {got}")
            return 1
        rows += 1
    if rows < 100:
        print(f"only {rows} rows: the table is short")
        return 1
    print(f"{rows} rows match the register XML at cecc0e96")
    return 0


if __name__ == "__main__":
    sys.exit(main())
