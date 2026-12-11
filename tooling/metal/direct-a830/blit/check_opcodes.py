#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares the blit packet table (test_blit.sh's --opcodes output) with
adreno_pm4.xml of the pinned Mesa revision. Reads the table from stdin."""
import sys
import xml.etree.ElementTree as ET


def number(text):
    return int(text, 16) if text.lower().startswith("0x") else int(text)


def local(element):
    """Tag without its namespace: the XML carries a default namespace."""
    return element.tag.rsplit("}", 1)[-1]


def named(xml, tag):
    return {element.get("name"): element for element in xml.iter() if local(element) == tag}


def values(element, name):
    return [number(value.get("value")) for value in element.iter()
            if local(value) == "value" and value.get("name") == name]


def main():
    xml = ET.parse(sys.argv[1]).getroot()
    domains = named(xml, "domain")
    enums = named(xml, "enum")
    rows = 0
    for line in sys.stdin:
        kind, rest = line.split(None, 1)
        name, want = rest.rsplit(None, 1)
        got = None
        if kind == "value":
            enum = enums["adreno_pm4_type3_packets"]
            got = values(enum, name)[0]
        elif kind == "event":
            got = values(enums["vgt_event_type"], name)[0]
        elif kind in ("bit", "bitfield"):
            domain, field = name.split(" ", 1)
            match = [b for b in domains[domain].iter() if local(b) == "bitfield" and b.get("name") == field]
            if match:
                got = number(match[0].get("pos") or match[0].get("low"))
        elif kind == "bitvalue":
            domain, value_name = name.split(" ", 1)
            for field in domains[domain].iter():
                enum = enums.get(field.get("type")) if local(field) == "bitfield" else None
                hit = values(enum, value_name) if enum is not None else []
                if hit:
                    got = hit[0]
        if got != int(want):
            print(f"{kind} {name}: table says {want}, XML says {got}")
            return 1
        rows += 1
    print(f"{rows} rows match adreno_pm4.xml")
    return 0


if __name__ == "__main__":
    sys.exit(main())
