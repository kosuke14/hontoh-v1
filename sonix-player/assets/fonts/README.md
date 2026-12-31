# Fonts used to generate the Hontoh logo

`GoogleSansFlex-Variable.ttf` is Google Sans Flex, licensed under the SIL Open
Font License 1.1 (https://openfontlicense.org). It is used by
`tools/make_logo.py` to render the Hontoh mark with varied weight, width,
optical size and roundness; the firmware embeds the rendered logo images, not
the font itself.


## Noto Sans UI fonts

- `default.otf` — Noto Sans Regular (Latin, Greek, Cyrillic), SIL OFL 1.1
- `bold.otf` — Noto Sans Bold (optional bold download), SIL OFL 1.1
- `japanese.otf`, `japanese-bold.otf` — Noto Sans CJK JP subsets, SIL OFL 1.1
- `korean.otf` — Noto Sans CJK KR subset, SIL OFL 1.1
- `thai*.otf`, `arabic*.otf` — Noto Sans Thai / Arabic, SIL OFL 1.1

CJK subsets keep the character coverage of the previous Japanese/Korean UI
faces plus all shipped UI language strings, fitting the V1 rootfs budget.

- `symbols.ttf` — fallback symbols: squared E (U+1F170) and check mark (U+2713).
