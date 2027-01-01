#!/usr/bin/python3
"""Arx remaster: finer versions of the in-game interface (book, inventory, gems, a few item icons),
computed from the player's own originals in the same way as the menu, see make_menu.py.

Usage: make_ui.py ORIGINAL_DIR OUTPUT_DIR [NAME_PART ...]   (ORIGINAL_DIR: unpacked game data)
Left out on purpose: the torch and stealth indicators (their faint glow stays exactly as it is) and the cursor.
"""
import os, sys
from make_menu import convert

# name under graph/, see-through where the brightest channel is not above this (None = no holes), kind
# Only the book: it is drawn about three times as large as its pictures. The inventory bag, its buttons, the
# gems, the book and backpack icons and the item icons are drawn at about one screen pixel per original pixel
# (with a normal interface scale), so finer ones look the same and are left out.
PICTURES = [
    ('interface/book/ingame_books.bmp', 0, 'painted'),
    ('interface/book/character_sheet/char_sheet_book.bmp', 0, 'sheet'),
    ('interface/book/spellbook.bmp', 0, 'painted'),
    ('interface/book/questbook.bmp', 0, 'painted'),
    ('interface/book/left_corner.bmp', 0, 'outline'),
    ('interface/book/right_corner.jpg', None, 'outline'),
] + [(f'interface/book/bookmark_{n}.bmp', 0, 'outline') for n in ('char', 'magic', 'map', 'quest')] \
  + [(f'interface/book/current_page/current_{i}.bmp', 0, 'outline') for i in range(1, 11)]


def main():
    source, output = sys.argv[1], sys.argv[2]
    for name, hole, kind in PICTURES:
        if len(sys.argv) > 3 and not any(part in name for part in sys.argv[3:]):
            continue
        if os.path.exists(os.path.join(source, 'graph', name)):
            convert(source, output, name, hole, kind)
        else:
            print(f'{name}: not there')


main()
