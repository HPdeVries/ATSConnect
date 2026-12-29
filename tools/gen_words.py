#!/usr/bin/env python3
"""Turn your own word list into main/panel/ats_words_local.inc.

    python3 tools/gen_words.py my_words.tsv

One word per line: the word number, a TAB, the text. UTF-8. Blank lines and
lines starting with # are ignored. The output is gitignored. See
docs/ZONE_NAMES.md for where the numbers come from.
"""
import pathlib
import sys

PANEL = pathlib.Path(__file__).resolve().parents[1] / "main" / "panel"


def parse(text):
    words = {}
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        index, tab, word = line.partition("\t")
        word = word.strip()
        if not tab or not index.strip().isdigit() or not word:
            raise ValueError(f"line {number}: expected <number><TAB><text>")
        index = int(index)
        if not 1 <= index <= 1023:
            raise ValueError(f"line {number}: word number {index} is outside 1..1023")
        if index in words:
            raise ValueError(f"line {number}: word number {index} appears twice")
        if any(ord(c) < 0x20 for c in word):
            raise ValueError(f"line {number}: control character in text")
        words[index] = word
    if not words:
        raise ValueError("no words found")
    return words


def render(words):
    # "??" is split so a word can never form a C trigraph.
    def quote(s):
        return s.replace("\\", "\\\\").replace('"', '\\"').replace("??", '?""?')
    return "".join(f'    {{ {i}, "{quote(w)}" }},\n' for i, w in sorted(words.items()))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    try:
        words = parse(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError) as e:
        sys.exit(f"error: {e}")
    out = PANEL / "ats_words_local.inc"
    out.write_text(render(words), encoding="utf-8")
    (PANEL / "ats_words.c").touch()  # a newly created include is not a known dependency yet
    print(f"wrote {out} ({len(words)} words)")


if __name__ == "__main__":
    main()
