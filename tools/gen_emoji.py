#!/usr/bin/env python3
"""
Generate firmware/ui/EmojiData.h: the colour emoji bitmaps MeshDeck draws in
chat, plus the small lookup tables the emoji code needs.

Artwork: Twemoji by Twitter, Inc. and other contributors (jdecked/twemoji fork),
graphics licensed CC-BY 4.0 (https://creativecommons.org/licenses/by/4.0/).
The 72x72 PNGs are downloaded (and cached) from the pinned release below and
scaled down to two sizes:

  * EMOJI_SM px - normal chat text (5x7 font at size 1, 10 px line)
  * EMOJI_LG px - large chat text (font size 2) and the emoji picker

Each pixel is stored as RGB565 plus a 4-bit alpha (two pixels per byte) so the
emoji blend smoothly into any bubble colour. Everything is `const`, so it lives
in flash, not RAM.

The reaction index list (MCO_REACT) is the emoji order MeshCore Open uses for
its compact "r:HASH:II" reactions (zjs81/meshcore-open, MIT licence,
lib/widgets/emoji_picker.dart: quickEmojis + smileys + gestures + hearts +
objects). MeshDeck only reads that format; it sends MeshCore One style
reactions, which carry the emoji itself.

Usage:
  python3 tools/gen_emoji.py [--cache DIR]

Needs Pillow (pip install pillow) and network access on the first run.
"""
import argparse
import os
import sys
import unicodedata
import urllib.request

from PIL import Image

TWEMOJI_TAG = "v16.0.1"
TWEMOJI_URL = "https://raw.githubusercontent.com/jdecked/twemoji/%s/assets/72x72/%s.png"
# Unicode emoji property data: which code points are text-style by default and
# need U+FE0F after them to show as emoji on phones.
EMOJI_DATA_URL = "https://www.unicode.org/Public/16.0.0/ucd/emoji/emoji-data.txt"

SM = 10
LG = 18

# Picker order, by category. Single code points only (variation selector,
# skin tones and ZWJ joins are handled in the firmware).
CATEGORIES = [
    ("Smileys", """
1f600 1f603 1f604 1f601 1f606 1f605 1f923 1f602 1f642 1f643 1fae0 1f609 1f60a 1f607
1f970 1f60d 1f929 1f618 1f617 263a 1f61a 1f619 1f972 1f60b 1f61b 1f61c 1f92a 1f61d
1f911 1f917 1f92d 1fae2 1fae3 1f92b 1f914 1fae1 1f910 1f928 1f610 1f611 1f636 1fae5
1f60f 1f612 1f644 1f62c 1f925 1f60c 1f614 1f62a 1f924 1f634 1f637 1f912 1f915 1f922
1f92e 1f927 1f975 1f976 1f974 1f635 1f92f 1f920 1f973 1f978 1f60e 1f913 1f9d0 1f615
1fae4 1f61f 1f641 2639 1f62e 1f62f 1f632 1f633 1f97a 1f979 1f626 1f627 1f628 1f630
1f625 1f622 1f62d 1f631 1f616 1f623 1f61e 1f613 1f629 1f62b 1f971 1f624 1f621 1f620
1f92c 1f608 1f47f 1f480 2620 1f4a9 1f921 1f479 1f47a 1f47b 1f47d 1f47e 1f916 1f63a
1f638 1f639 1f63b 1f63c 1f63d 1f640 1f63f 1f63e 1f648 1f649 1f64a
"""),
    ("Hands & people", """
1f44d 1f44e 1f44c 1f90c 1f90f 270c 1f91e 1f91f 1f918 1f919 1f448 1f449 1f446 1f447
261d 1f44b 1f91a 1f590 270b 1f596 1f44f 1f64c 1fae1 1f450 1f932 1f91d 1f64f 270d
1f485 1f933 1f4aa 1f44a 270a 1f91b 1f91c 1faf6 1f440 1f441 1f444 1f445 1f937 1f926
1f645 1f646 1f64b 1f647 1f64d 1f64e 1f481 1f483 1f57a 1f6b6 1f3c3 1f6b4 1f476 1f466
1f467 1f468 1f469 1f474 1f475 1f46e 1f477 1f482 1f575 1f385 1f47c 1f9d9 1f9df
"""),
    ("Hearts & symbols", """
2764 1f9e1 1f49b 1f49a 1f499 1f49c 1f5a4 1f90d 1f90e 1fa77 1fa75 1f494 1f495 1f49e
1f493 1f497 1f496 1f498 1f49d 1f49f 1f48c 1f48b 1f4af 1f4a2 1f4a5 1f4ab 1f4a6 1f4a8
1f573 1f4ac 1f5e8 1f5ef 1f4ad 1f4a4 2705 2611 2714 274c 274e 2716 2795 2796 2797
2753 2754 2755 2757 203c 2049 26a0 26d4 1f6ab 1f6a8 2b50 1f31f 2728 26a1 1f525
1f4a1 1f514 1f515 1f534 1f7e0 1f7e1 1f7e2 1f535 1f7e3 26ab 26aa 1f7e5 1f7e9 1f7e6
2b06 2b07 2b05 27a1 1f504 1f51d 1f197 1f198 1f195 1f192 2139 267b 2622 2623 1f3c1
1f6a9 1f3b5 1f3b6 1f4f6 2795
"""),
    ("Nature & weather", """
2600 1f324 26c5 1f325 2601 1f326 1f327 26c8 1f329 1f328 2744 2603 26c4 1f32c 1f32a
1f32b 1f308 2602 2614 1f4a7 1f30a 1f319 1f315 1f311 1f30d 1f30e 1f30f 1f321 1f332
1f333 1f334 1f335 1f33b 1f339 1f337 1f338 1f33a 1f340 1f341 1f342 1f344 26f0 1f3d4
1f30b 1f3d5 1f3d6 1f436 1f431 1f42d 1f430 1f98a 1f43b 1f43c 1f428 1f42f 1f981 1f42e
1f437 1f438 1f435 1f414 1f427 1f426 1f985 1f989 1f987 1f43a 1f417 1f434 1f984 1f41d
1f98b 1f40c 1f41e 1f422 1f40d 1f419 1f420 1f42c 1f433 1f988 1f40a 1f98c 1f43e 1f415
1f408
"""),
    ("Food & drink", """
2615 1f375 1f37a 1f37b 1f377 1f378 1f379 1f942 1f943 1f964 1f355 1f354 1f35f 1f32d
1f32e 1f37f 1f366 1f369 1f36a 1f382 1f370 1f36b 1f36c 1f34e 1f34c 1f353 1f349 1f347
1f34b 1f351 1f346 1f955 1f33d 1f336 1f951 1f950 1f35e 1f9c0 1f95a 1f953 1f357 1f35d
1f35c 1f363 1f35a
"""),
    ("Activities & objects", """
1f389 1f38a 1f388 1f381 1f380 1fa85 1fa86 1f384 1f383 1f386 1f387 1f3c6 1f947 1f948
1f949 1f3c5 26bd 26be 1f94e 1f3c0 1f3d0 1f3c8 1f3c9 1f3be 1f94f 1f3b3 1f3cf 1f3d1
1f3d2 1f94d 1f3d3 1f3f8 1f94a 1f94b 1f945 26f3 1f3a3 1f3ae 1f3b2 1f3af 1f3b8 1f3a4
1f3a7 1f3ee 1fa94 1f4f7 1f3a5 1f4fa 1f4fb 1f4f1 1f4de 260e 1f4bb 2328 1f5a5 1f50b
1faab 1f50c 1f4e1 1f6f0 1f4e2 1f4e3 1f4eb 2709 1f4e7 1f4e6 1f4dd 270f 1f4cc 1f4cd
1f4ce 1f4c5 1f4c8 1f4c9 1f4ca 1f4cb 1f4d6 1f4da 1f50d 1f512 1f513 1f511 1f528 1f527
1f529 2699 1f9f0 1f9ed 1f5fa 1f526 1f56f 1f9ef 1fa79 1f48a 1f489 23f0 231a 23f3 231b
23f1 1f4b0 1f4b5 1f4b8 1f48e 1f6d2
"""),
    ("Travel & places", """
1f3e0 1f3e1 1f3e2 1f3e5 1f3eb 26ea 26fa 1f3f0 1f5fc 1f697 1f695 1f699 1f68c 1f691
1f692 1f693 1f69a 1f69c 1f6b2 1f6f5 1f3cd 1f682 1f686 2708 1f681 1f680 26f5 1f6a4
2693 26fd 1f6a6 1f6a7
"""),
]

# MeshCore Open reaction emoji, in index order (see module docstring).
MCO_REACT = """
1f44d 2764-fe0f 1f602 1f389 1f44f 1f525 1f600 1f603 1f604 1f601 1f605 1f602 1f923
1f60a 1f607 1f642 1f643 1f609 1f60c 1f60d 1f970 1f618 1f617 1f619 1f61a 1f60b 1f61b
1f61d 1f61c 1f92a 1f928 1f9d0 1f913 1f60e 1f978 1f929 1f973 1f60f 1f612 1f61e 1f614
1f61f 1f615 1f641 1f623 1f616 1f62b 1f629 1f97a 1f622 1f62d 1f624 1f620 1f621 1f92c
1f92f 1f633 1f975 1f976 1f631 1f628 1f630 1f625 1f613 1f917 1f914 1f92d 1f92b 1f925
1f636 1f44d 1f44e 1f44a 270a 1f91b 1f91c 1f91e 270c-fe0f 1f91f 1f918 1f44c 1f90c
1f90f 1f448 1f449 1f446 1f447 261d-fe0f 1f44b 1f91a 1f590-fe0f 270b 1f596 1f44f 1f64c
1f450 1f932 1f91d 1f64f 270d-fe0f 1f485 1f933 1f4aa 2764-fe0f 1f9e1 1f49b 1f49a 1f499
1f49c 1f5a4 1f90d 1f90e 1f494 2764-fe0f-200d-1f525 2764-fe0f-200d-1fa79 1f495 1f49e
1f493 1f497 1f496 1f498 1f49d 1f49f 1f48c 1f4a2 1f4a5 1f4ab 1f4a6 1f4a8 1f573-fe0f
1f4ac 1f441-fe0f-200d-1f5e8-fe0f 1f5e8-fe0f 1f5ef-fe0f 1f4ad 1f389 1f38a 1f388 1f381
1f380 1fa85 1fa86 1f3c6 1f947 1f948 1f949 26bd 26be 1f94e 1f3c0 1f3d0 1f3c8 1f3c9
1f3be 1f94f 1f3b3 1f3cf 1f3d1 1f3d2 1f94d 1f3d3 1f3f8 1f94a 1f94b 1f945 26f3 1f525
2b50 1f31f 2728 26a1 1f4a1 1f526 1f3ee 1fa94 1f4f1 1f4bb 231a 1f4f7 1f4fa 1f4fb 1f3b5
1f3b6 1f680
""".split()

# Quick reactions offered first when reacting from the device (same as the
# phone apps' quick row).
QUICK = "1f44d 2764 1f602 1f389 1f44f 1f525 1f62e 1f622".split()

# Latin-1 / Latin Extended-A letters that don't decompose to an ASCII base
LATIN_SPECIAL = {
    0xA0: " ", 0xA1: "!", 0xA2: "c", 0xA3: "L", 0xA5: "Y", 0xA6: "|", 0xA7: "S",
    0xA9: "c", 0xAB: "<<", 0xAC: "-", 0xAD: "-", 0xAE: "R", 0xB0: "o", 0xB1: "+-",
    0xB2: "2", 0xB3: "3", 0xB5: "u", 0xB6: "P", 0xB7: ".", 0xB9: "1", 0xBA: "o",
    0xAA: "a", 0xBB: ">>", 0xBF: "?", 0xC6: "AE", 0xD0: "D", 0xD7: "x", 0xD8: "O",
    0xDE: "Th", 0xDF: "ss", 0xE6: "ae", 0xF0: "d", 0xF7: "/", 0xF8: "o", 0xFE: "th",
    0x110: "D", 0x111: "d", 0x126: "H", 0x127: "h", 0x131: "i", 0x132: "IJ",
    0x133: "ij", 0x138: "k", 0x13F: "L", 0x140: "l", 0x141: "L", 0x142: "l",
    0x149: "n", 0x14A: "N", 0x14B: "n", 0x152: "OE", 0x153: "oe", 0x166: "T",
    0x167: "t",
}


def parse_list(s):
    return [int(x, 16) for x in s.split()]


def fold_latin(cp):
    if cp in LATIN_SPECIAL:
        return LATIN_SPECIAL[cp]
    d = unicodedata.normalize("NFD", chr(cp))
    base = "".join(ch for ch in d if ord(ch) < 0x80)
    if base and all(0x20 <= ord(ch) < 0x7F for ch in base):
        return base
    return ""


def fetch(cp, cache):
    name = "%x" % cp
    path = os.path.join(cache, name + ".png")
    if not os.path.exists(path):
        url = TWEMOJI_URL % (TWEMOJI_TAG, name)
        with urllib.request.urlopen(url, timeout=30) as r:
            data = r.read()
        with open(path + ".tmp", "wb") as f:
            f.write(data)
        os.replace(path + ".tmp", path)
    return Image.open(path).convert("RGBA")


def emoji_presentation(cache):
    path = os.path.join(cache, "emoji-data-16.0.0.txt")
    if not os.path.exists(path):
        with urllib.request.urlopen(EMOJI_DATA_URL, timeout=30) as r:
            data = r.read()
        with open(path, "wb") as f:
            f.write(data)
    pres = set()
    for line in open(path, encoding="utf-8"):
        line = line.split("#")[0].strip()
        if not line:
            continue
        rng, prop = [x.strip() for x in line.split(";")[:2]]
        if prop != "Emoji_Presentation":
            continue
        if ".." in rng:
            a, b = [int(x, 16) for x in rng.split("..")]
        else:
            a = b = int(rng, 16)
        pres.update(range(a, b + 1))
    return pres


def scale(img, px):
    # premultiplied resize so transparent edges don't go dark
    small = img.convert("RGBa").resize((px, px), Image.LANCZOS).convert("RGBA")
    rgb, alpha = [], []
    for y in range(px):
        for x in range(px):
            r, g, b, a = small.getpixel((x, y))
            a4 = (a * 15 + 127) // 255
            if a4 == 0:
                r = g = b = 0
            rgb.append(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3))
            alpha.append(a4)
    packed = []
    for i in range(0, len(alpha), 2):
        lo = alpha[i]
        hi = alpha[i + 1] if i + 1 < len(alpha) else 0
        packed.append(lo | (hi << 4))
    return rgb, packed


def c_escape_utf8(s):
    return "".join("\\x%02X" % b for b in s.encode("utf-8"))


def emit_array(out, ctype, name, values, per_line, fmt):
    out.append("static const %s %s[%d] = {" % (ctype, name, len(values)))
    for i in range(0, len(values), per_line):
        out.append("  " + ",".join(fmt % v for v in values[i:i + per_line]) + ",")
    out.append("};")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cache", default=os.path.expanduser("~/.cache/meshdeck-twemoji-" + TWEMOJI_TAG))
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument("--out", default=os.path.join(here, "..", "firmware", "ui", "EmojiData.h"))
    args = ap.parse_args()
    os.makedirs(args.cache, exist_ok=True)

    # picker order (de-duplicated) and the full set (picker + MCO bases + quick)
    pick = []
    cats = []
    for cname, lst in CATEGORIES:
        start = len(pick)
        for cp in parse_list(lst):
            if cp not in pick:
                pick.append(cp)
        cats.append((cname, start))
    extra = []
    for e in MCO_REACT + QUICK:
        base = int(e.split("-")[0], 16)
        if base not in pick and base not in extra:
            extra.append(base)
    if extra:
        print("note: in reaction lists but not in the picker:", " ".join("%x" % c for c in extra))
    allcps = sorted(set(pick + extra))
    index = {cp: i for i, cp in enumerate(allcps)}

    sm_rgb, sm_a, lg_rgb, lg_a = [], [], [], []
    for n, cp in enumerate(allcps):
        img = fetch(cp, args.cache)
        r, a = scale(img, SM)
        sm_rgb += r
        sm_a += a
        r, a = scale(img, LG)
        lg_rgb += r
        lg_a += a
        if n % 50 == 0:
            print("  %d/%d" % (n, len(allcps)), file=sys.stderr)

    out = []
    out.append("// AUTO-GENERATED by tools/gen_emoji.py - do not edit by hand.")
    out.append("//")
    out.append("// Emoji artwork: Twemoji %s (https://github.com/jdecked/twemoji)," % TWEMOJI_TAG)
    out.append("// Copyright Twitter / jdecked and other contributors, licensed CC-BY 4.0")
    out.append("// (https://creativecommons.org/licenses/by/4.0/). Scaled to %d and %d px," % (SM, LG))
    out.append("// RGB565 + 4-bit alpha. See THIRD_PARTY.md.")
    out.append("// MCO_REACT: MeshCore Open reaction emoji order (zjs81/meshcore-open, MIT).")
    out.append("#pragma once")
    out.append("#include <stdint.h>")
    out.append("")
    out.append("#define EMOJI_N   %d" % len(allcps))
    out.append("#define EMOJI_SM  %d" % SM)
    out.append("#define EMOJI_LG  %d" % LG)
    out.append("#define EMOJI_PICK_N  %d" % len(pick))
    out.append("#define EMOJI_CAT_N   %d" % len(cats))
    out.append("#define EMOJI_QUICK_N %d" % len(QUICK))
    out.append("#define MCO_REACT_N   %d" % len(MCO_REACT))
    out.append("")
    out.append("// sorted code points; the bitmap of EMOJI_CP[i] is entry i below")
    emit_array(out, "uint32_t", "EMOJI_CP", allcps, 10, "0x%X")
    out.append("// picker order (indexes into EMOJI_CP)")
    emit_array(out, "uint16_t", "EMOJI_PICK", [index[c] for c in pick], 16, "%d")
    out.append("static const char* const EMOJI_CAT_NAME[EMOJI_CAT_N] = {")
    out.append("  " + ", ".join('"%s"' % n for n, _ in cats))
    out.append("};")
    emit_array(out, "uint16_t", "EMOJI_CAT_START", [s for _, s in cats], 16, "%d")
    emit_array(out, "uint16_t", "EMOJI_QUICK", [index[int(c, 16)] for c in QUICK], 16, "%d")
    out.append("static const char* const MCO_REACT[MCO_REACT_N] = {")
    for e in MCO_REACT:
        s = "".join(chr(int(x, 16)) for x in e.split("-"))
        out.append('  "%s",' % c_escape_utf8(s))
    out.append("};")
    pres = emoji_presentation(args.cache)
    vs16 = [cp for cp in allcps if cp not in pres]
    out.append("// emoji that are text-style by default: send them followed by U+FE0F")
    out.append("#define EMOJI_VS16_N %d" % len(vs16))
    emit_array(out, "uint32_t", "EMOJI_VS16", vs16, 10, "0x%X")
    out.append("// U+00A0..U+017F folded to ASCII (\"\" = no fold)")
    fold = []
    for cp in range(0xA0, 0x180):
        f = fold_latin(cp)
        assert len(f) <= 2, (hex(cp), f)   # never longer than the 2-byte UTF-8 it replaces
        fold.append(f)
    out.append("static const char FOLD_LATIN[%d][3] = {" % len(fold))
    for i in range(0, len(fold), 12):
        out.append("  " + ",".join('"%s"' % f.replace("\\", "\\\\").replace('"', '\\"') for f in fold[i:i + 12]) + ",")
    out.append("};")
    out.append("")
    emit_array(out, "uint16_t", "EMOJI_SM_RGB", sm_rgb, 20, "0x%04X")
    emit_array(out, "uint8_t", "EMOJI_SM_A", sm_a, 32, "0x%02X")
    emit_array(out, "uint16_t", "EMOJI_LG_RGB", lg_rgb, 18, "0x%04X")
    emit_array(out, "uint8_t", "EMOJI_LG_A", lg_a, 32, "0x%02X")
    with open(args.out, "w", newline="\n") as f:
        f.write("\n".join(out) + "\n")
    flash = len(allcps) * ((SM * SM + LG * LG) * 2 + (SM * SM + 1) // 2 + (LG * LG + 1) // 2)
    print("wrote %s: %d emoji (%d in picker), ~%d KB of bitmaps" % (args.out, len(allcps), len(pick), flash // 1024))


if __name__ == "__main__":
    main()
