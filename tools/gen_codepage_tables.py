#!/usr/bin/env python3
"""Generate src/trt/codepage_tables.inc — real conversion tables for the
codepages Tiramisu claims to support (media audit 2026-12-22 fix 2).

Source data: Python's stdlib codecs, which encode the Unicode Consortium /
vendor mapping tables for these codepages. This is mapping *data*, not code
copied from Wine or Windows. Where Microsoft's shipped table is known to
differ from the generic mapping, an explicit override below wins and is
commented (the classic CP932 JIS-vs-MS divergences, CP936 euro, CP949 0x80).

Layout emitted (consumed by src/trt/codepage.cpp):
  DBCS pairs are packed u32: (lead<<24)|(trail<<16)|unicode, sorted.
  struct trt_cp_table {
    u32 cp; u32 max_char; const char* name;
    const u16* single;      // 128 entries, bytes 0x80..0xFF; 0xFFFF undefined
    const u32* pairs; u32 pair_count;   // packed, sorted by code (DBCS)
    u8 lead[12];            // CPINFO lead-byte ranges, 0-terminated pairs
  };
  static const trt_cp_table k_cp_tables[] = { ... };

ASCII 0x00..0x7F is identity in every table here (CP932 0x5C/0x7E included,
matching Windows). OEM graphics for 0x01..0x1F/0x7F are handled in
codepage.cpp, not baked in, so the identity range stays honest.
"""
import codecs
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "src", "trt", "codepage_tables.inc")

# cp -> (python codec, display name for CPINFOEX, is_dbcs)
SBCS = [
    (437,   "cp437",     "437 (OEM - United States)"),
    (720,   "cp720",     "720 (OEM - Arabic)"),
    (737,   "cp737",     "737 (OEM - Greek)"),
    (775,   "cp775",     "775 (OEM - Baltic)"),
    (850,   "cp850",     "850 (OEM - Multilingual Latin I)"),
    (852,   "cp852",     "852 (OEM - Latin II)"),
    (855,   "cp855",     "855 (OEM - Cyrillic)"),
    (857,   "cp857",     "857 (OEM - Turkish)"),
    (858,   "cp858",     "858 (OEM - Multilingual Latin I + Euro)"),
    (860,   "cp860",     "860 (OEM - Portuguese)"),
    (861,   "cp861",     "861 (OEM - Icelandic)"),
    (862,   "cp862",     "862 (OEM - Hebrew)"),
    (863,   "cp863",     "863 (OEM - French Canadian)"),
    (864,   "cp864",     "864 (OEM - Arabic)"),
    (865,   "cp865",     "865 (OEM - Nordic)"),
    (866,   "cp866",     "866 (OEM - Russian)"),
    (869,   "cp869",     "869 (OEM - Modern Greek)"),
    (874,   "cp874",     "874 (ANSI/OEM - Thai)"),
    (1250,  "cp1250",    "1250 (ANSI - Central Europe)"),
    (1251,  "cp1251",    "1251 (ANSI - Cyrillic)"),
    (1252,  "cp1252",    "1252 (ANSI - Latin I)"),
    (1253,  "cp1253",    "1253 (ANSI - Greek)"),
    (1254,  "cp1254",    "1254 (ANSI - Turkish)"),
    (1255,  "cp1255",    "1255 (ANSI - Hebrew)"),
    (1256,  "cp1256",    "1256 (ANSI - Arabic)"),
    (1257,  "cp1257",    "1257 (ANSI - Baltic)"),
    (1258,  "cp1258",    "1258 (ANSI/OEM - Vietnamese)"),
    (10000, "mac_roman", "10000 (MAC - Roman)"),
    (20866, "koi8_r",    "20866 (Russian - KOI8-R)"),
    (21866, "koi8_u",    "21866 (Ukrainian - KOI8-U)"),
    (28591, "iso8859_1", "28591 (ISO 8859-1 Latin I)"),
    (28592, "iso8859_2", "28592 (ISO 8859-2 Central Europe)"),
    (28593, "iso8859_3", "28593 (ISO 8859-3 Latin 3)"),
    (28594, "iso8859_4", "28594 (ISO 8859-4 Baltic)"),
    (28595, "iso8859_5", "28595 (ISO 8859-5 Cyrillic)"),
    (28596, "iso8859_6", "28596 (ISO 8859-6 Arabic)"),
    (28597, "iso8859_7", "28597 (ISO 8859-7 Greek)"),
    (28598, "iso8859_8", "28598 (ISO 8859-8 Hebrew)"),
    (28599, "iso8859_9", "28599 (ISO 8859-9 Turkish)"),
    (28600, "iso8859_10", "28600 (ISO 8859-10 Latin 6)"),
    (28603, "iso8859_13", "28603 (ISO 8859-13 Estonian)"),
    (28604, "iso8859_14", "28604 (ISO 8859-14 Celtic)"),
    (28605, "iso8859_15", "28605 (ISO 8859-15 Latin 9)"),
    (20127, None,        "20127 (US-ASCII)"),  # >0x7F all undefined
]

DBCS = [
    (932, "cp932", "932 (ANSI/OEM - Japanese Shift-JIS)",
     [(0x81, 0x9F), (0xE0, 0xFC)]),
    (936, "cp936", "936 (ANSI/OEM - Simplified Chinese GBK)",
     [(0x81, 0xFE)]),
    (949, "cp949", "949 (ANSI/OEM - Korean Unified Hangul)",
     [(0x81, 0xFE)]),
    (950, "cp950", "950 (ANSI/OEM - Traditional Chinese Big5)",
     [(0x81, 0xFE)]),
]

# Microsoft-table overrides where the generic mapping differs.
# CP932: the six classic JIS X 0208 vs MS divergences. Python follows JIS
# (8160 -> U+FF5E fullwidth tilde); Windows maps to U+301C wave dash, etc.
PAIR_OVERRIDES = {
    932: {0x8160: 0x301C, 0x8161: 0x2016, 0x817C: 0x2212,
          0x8191: 0x00A2, 0x8192: 0x00A3, 0x81CA: 0x00AC},
}
# Single-byte overrides: CP936 0x80 is the euro sign in Windows (Python's
# gbk treats 0x80 as a lead byte); CP949 0x80 maps to U+0080 in the MS table.
SINGLE_OVERRIDES = {
    936: {0x80: 0x20AC},
    949: {0x80: 0x0080},
}


def decode_one(codec, data):
    try:
        s = codecs.decode(data, codec)
    except Exception:
        return None
    if len(s) != 1:
        return None
    cp = ord(s)
    return cp if cp <= 0xFFFF else None


def single_table(cp, codec):
    out = []
    for b in range(0x80, 0x100):
        v = decode_one(codec, bytes([b])) if codec else None
        out.append(v if v is not None else 0xFFFF)
    for b, v in SINGLE_OVERRIDES.get(cp, {}).items():
        out[b - 0x80] = v
    return out


def pair_table(cp, codec, lead_ranges):
    pairs = {}
    for lo, hi in lead_ranges:
        for lead in range(lo, hi + 1):
            for trail in range(0x40, 0xFF):
                if trail == 0x7F:
                    continue
                v = decode_one(codec, bytes([lead, trail]))
                if v is not None:
                    pairs[(lead << 8) | trail] = v
    for code, v in PAIR_OVERRIDES.get(cp, {}).items():
        pairs[code] = v
    return sorted(pairs.items())


def fmt_u16(vals, per=12):
    lines = []
    for i in range(0, len(vals), per):
        lines.append("    " + ",".join("0x%04X" % v for v in vals[i:i + per]) + ",")
    return "\n".join(lines)


def fmt_pairs(pairs, per=8):
    vals = [(code << 16) | uni for code, uni in pairs]
    lines = []
    for i in range(0, len(vals), per):
        lines.append("    " + ",".join("0x%08X" % v
                                        for v in vals[i:i + per]) + ",")
    return "\n".join(lines)


def main():
    out = []
    out.append("// GENERATED by tools/gen_codepage_tables.py — do not hand-edit.")
    out.append("// Mapping data: Python stdlib codecs (Unicode/vendor tables)")
    out.append("// plus the documented Microsoft overrides in the generator.")
    out.append("")
    entries = []
    total_pairs = 0
    for cp, codec, name in SBCS:
        singles = single_table(cp, codec)
        out.append("static const u16 k_cp%d_single[128] = {" % cp)
        out.append(fmt_u16(singles))
        out.append("};")
        entries.append((cp, 1, name, "k_cp%d_single" % cp, "nullptr", 0,
                        [0] * 12))
    for cp, codec, name, leads in DBCS:
        singles = single_table(cp, codec)
        pairs = pair_table(cp, codec, leads)
        total_pairs += len(pairs)
        out.append("static const u16 k_cp%d_single[128] = {" % cp)
        out.append(fmt_u16(singles))
        out.append("};")
        out.append("static const u32 k_cp%d_pairs[%d] = {" %
                   (cp, len(pairs)))
        out.append(fmt_pairs(pairs))
        out.append("};")
        lead = []
        for lo, hi in leads:
            lead += [lo, hi]
        lead += [0] * (12 - len(lead))
        entries.append((cp, 2, name, "k_cp%d_single" % cp,
                        "k_cp%d_pairs" % cp, len(pairs), lead))
        print("cp%d: %d pairs" % (cp, len(pairs)), file=sys.stderr)
    out.append("")
    out.append("static const trt_cp_table k_cp_tables[] = {")
    for cp, maxch, name, single, pairs, npairs, lead in entries:
        out.append('    {%d, %d, "%s", %s, %s, %d, {%s}},' %
                   (cp, maxch, name, single, pairs, npairs,
                    ",".join("0x%02X" % b for b in lead)))
    out.append("};")
    out.append("")
    text = "\n".join(out)
    with open(OUT, "w") as f:
        f.write(text)
    print("wrote %s: %d codepages, %d DBCS pairs, %d bytes" %
          (OUT, len(entries), total_pairs, len(text)), file=sys.stderr)


if __name__ == "__main__":
    main()
