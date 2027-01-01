#!/usr/bin/python3
"""Arx remaster: finer versions of the main menu pictures, computed from the player's own originals.

Nothing is invented: a sharp cubic enlargement, JPG blocks smoothed away, a little averaging along the lines that
are already drawn, and then a correction so that shrunk back to its old size the picture has the original's
colours again. Values never leave the range of the neighbouring original pixels, so there are no halos.
The results contain original game art: made locally, never committed or shared.

Usage: make_menu.py ORIGINAL_DIR OUTPUT_DIR   (ORIGINAL_DIR: unpacked game data, "arxtool unpak")
"""
import os, sys
import numpy as np
from make_textures import load, save, blur, sample

SCALE = 4

# name, see-through where the brightest channel is not above this (bitmaps), None = not a bitmap with holes
PICTURES = [
    ('menus/menu_main_background.jpg', None),
    ('menus/menu_console_background_border.bmp', 0),
    ('menus/menu_checkbox_off.bmp', 0),
    ('menus/menu_checkbox_on.jpg', None),
    ('menus/menu_slider_on.jpg', None),
    ('menus/menu_slider_off.jpg', None),
    ('menus/menu_slider_button_left.bmp', 0),
    ('menus/menu_slider_button_right.bmp', 0),
    ('menus/back.bmp', 0),
    ('menus/next.bmp', 0),
]
# The gauntlet cursor is left out: it is drawn so small that a finer one does not look different

# The lettering of the title on the background: left, top, right, bottom in original pixels
TITLE = (445, 0, 800, 88)
# The carved signs on the character sheet, same order
SHEET_ICONS = [(272, 22, 470, 72), (282, 104, 462, 262), (30, 54, 82, 216), (202, 54, 254, 216)]


def deblock(img):
    """Take out the small steps at the borders of the 8x8 blocks of a JPG, real edges stay"""
    img = img.copy()
    for axis in (1, 0):
        a = np.moveaxis(img, axis, 0)
        for x in range(8, a.shape[0] - 1, 8):
            step = a[x] - a[x - 1]
            small = np.clip(1.0 - np.abs(step).max(axis=-1, keepdims=True) / (14 / 255), 0, 1)
            a[x - 1] += step * small * 0.3
            a[x] -= step * small * 0.3
            a[x - 2] += step * small * 0.1
            a[x + 1] -= step * small * 0.1
    return img


def enlarge(img):
    h, w = img.shape[:2]
    y, x = np.mgrid[0:h * SCALE, 0:w * SCALE]
    return sample(img, (y + 0.5) / SCALE - 0.5, (x + 0.5) / SCALE - 0.5)


def neighbour_range(img):
    """Smallest and largest of the 3x3 original pixels around each place, for the enlarged picture"""
    pad = np.pad(img, ((1, 1), (1, 1), (0, 0)), 'edge')
    stack = np.stack([pad[1 + i:pad.shape[0] - 1 + i, 1 + j:pad.shape[1] - 1 + j]
                      for i in (-1, 0, 1) for j in (-1, 0, 1)])
    grow = lambda a: np.repeat(np.repeat(a, SCALE, 0), SCALE, 1)
    return grow(stack.min(0)), grow(stack.max(0))


def along_lines(img):
    """Average each pixel with its neighbours along the line that runs through it, which smooths the stairs"""
    lum = (img @ np.array([0.2126, 0.7152, 0.0722]))
    gy, gx = np.gradient(blur(lum[..., None], 1.5)[..., 0])
    xx, yy, xy = (blur((a * b)[..., None], 3.0)[..., 0] for a, b in ((gx, gx), (gy, gy), (gx, gy)))
    across = 0.5 * np.arctan2(2 * xy, xx - yy)
    tx, ty = -np.sin(across), np.cos(across)
    clear = np.sqrt((xx - yy) ** 2 + 4 * xy ** 2) / (xx + yy + 1e-9)
    y, x = np.mgrid[0:img.shape[0], 0:img.shape[1]].astype(float)
    total, weights = img.copy(), np.ones(img.shape[:2] + (1,))
    for d in (-3.0, -1.5, 1.5, 3.0):
        other = sample(img, y + ty * d, x + tx * d)
        close = np.exp(-(((other - img) / 0.12) ** 2).sum(-1, keepdims=True))
        total += other * close
        weights += close
    return img + (total / weights - img) * clear[..., None]


def shrink(img):
    h, w = img.shape[0] // SCALE, img.shape[1] // SCALE
    return img.reshape(h, SCALE, w, SCALE, -1).mean(axis=(1, 3))


def finer(img):
    low, high = neighbour_range(img)
    big = along_lines(np.clip(enlarge(img), low, high))
    # a little more contrast at the drawn edges, limited to what the neighbours have
    big = np.clip(big + 0.25 * (big - blur(big, 2.0)), low, high)
    for _ in range(3):  # bring back the colours of the original
        big = np.clip(big + enlarge(img - shrink(big)), low, high)
    return big


def local_range(value, radius):
    """Smallest and largest value within radius, smoothed"""
    low, high = value.copy(), value.copy()
    for axis in (0, 1):
        pad = [(radius, radius) if i == axis else (0, 0) for i in range(2)]
        for bound, pick in ((low, np.min), (high, np.max)):
            windows = np.lib.stride_tricks.sliding_window_view(np.pad(bound, pad, 'edge'), 2 * radius + 1, axis)
            bound[...] = pick(windows, axis=-1)
    soft = lambda a: blur(a[..., None], radius / 2)[..., 0]
    return soft(low), soft(high)


def smoothstep(a, b, x):
    t = np.clip((x - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


def outlines(big):
    """Soft threshold at the drawn edges: a smooth, clear outline, never brighter or darker than its sides"""
    lum = big @ np.array([0.2126, 0.7152, 0.0722])
    even = blur(lum[..., None], 1.8)[..., 0]
    low, high = local_range(even, 6)
    span = np.maximum(high - low, 1e-3)
    place = np.clip((even - low) / span, 0, 1)
    clear = smoothstep(0.10, 0.25, high - low)
    return np.clip(big + ((smoothstep(0.22, 0.78, place) - place) * span * clear)[..., None], 0, 1)


def outer_corners(img, size=10):
    """The almost black pixels outside the rounded corners of the frame: steps, not part of the drawing"""
    dark = img.max(axis=2) <= 10 / 255
    found = np.zeros_like(dark)
    h, w = dark.shape
    for ys in (range(size), range(h - 1, h - 1 - size, -1)):
        for xs in (range(size), range(w - 1, w - 1 - size, -1)):
            seen = [(ys[0], xs[0])]
            while seen:
                y, x = seen.pop()
                if y in ys and x in xs and dark[y, x] and not found[y, x]:
                    found[y, x] = True
                    seen += [(y + 1, x), (y - 1, x), (y, x + 1), (y, x - 1)]
    return found


def shadow_line(img, big, alpha):
    """The frame's dark line beside the gold, drawn as one even soft band along the smoothed inner edge"""
    inside = (img.max(axis=2) == 0) & ~outer_corners(img)
    near = blur(enlarge(inside.astype(float)[..., None]), 3.0)[..., 0]
    inner = smoothstep(0.4, 0.75, near)
    # Black only on the sides and in the corners, as in the original: along the top it has a brown edge of its
    # own and along the bottom the gold catches the light
    cols = np.arange(near.shape[1])[None, :] / SCALE
    side = np.clip((22 - np.minimum(cols, img.shape[1] - cols)) / 8, 0, 1)
    rows = np.arange(near.shape[0])[:, None] / SCALE
    line = smoothstep(0.05, 0.3, near) * side * np.clip((img.shape[0] - 7 - rows) / 6, 0, 1)
    dark = np.array([1, 1, 0]) / 255
    big = big + (dark - big) * line[..., None]
    alpha = alpha[..., 0]
    alpha = np.where(near > 0.02, 1 - inner, alpha)
    return big, alpha[..., None]


def soft_enlarge(img):
    low, high = neighbour_range(img)
    return along_lines(np.clip(enlarge(img), low, high))


def clear_outlines(img, big, region):
    """Smooth, clear outlines in one region (left, top, right, bottom in original pixels) of a painted picture"""
    left, top, right, bottom = region
    m = 8  # original pixels around the region, so that its edge has neighbours
    y0, x0 = max(top - m, 0), max(left - m, 0)
    part = outlines(soft_enlarge(img[y0:bottom + m, x0:right + m]))
    part = part[(top - y0) * SCALE:(bottom - y0) * SCALE, (left - x0) * SCALE:(right - x0) * SCALE]
    y, x = np.mgrid[0:part.shape[0], 0:part.shape[1]]
    across = np.minimum(x, x[:, ::-1])
    down = y[::-1] if top == 0 else np.minimum(y, y[::-1])  # no seam, but none needed at the picture's edge
    fade = np.clip(np.minimum(across, down) / 24, 0, 1)[..., None]
    area = big[top * SCALE:bottom * SCALE, left * SCALE:right * SCALE]
    area += (part - area) * fade


def convert(source, output, name, hole, kind):
    """kind: painted (pictures), soft (shaded things), outline (drawn shapes), frame (the menu's gold frame)"""
    path = os.path.join(source, 'graph', name)
    img = load(path)
    mask = None
    if hole is not None:
        mask = (img.max(axis=2) > hole).astype(float)[..., None]
        if kind == 'frame':
            mask[outer_corners(img)] = 0
        filled, known = img * mask, mask.copy()
        for _ in range(3):  # give the see-through pixels the colour next to them: no dark fringe
            total = sum(np.roll(filled * known, s, (0, 1)) for s in ((0, 1), (0, -1), (1, 0), (-1, 0)))
            count = sum(np.roll(known, s, (0, 1)) for s in ((0, 1), (0, -1), (1, 0), (-1, 0)))
            new = (known == 0) & (count > 0)
            filled = np.where(new, total / np.maximum(count, 1), filled)
            known = np.where(new, 1.0, known)
        img = filled
    elif name.endswith('.jpg'):
        img = deblock(img)
    if kind in ('painted', 'sheet'):
        big = finer(img)
        for region in SHEET_ICONS if kind == 'sheet' else [TITLE] if 'menu_main_background' in name else []:
            clear_outlines(img, big, region)
    else:
        big = soft_enlarge(img)  # no threshold on the frame: it would draw bands into the metal
        if kind == 'outline':
            big = outlines(big)
        low, high = neighbour_range(img)  # bring the colours back, within what the neighbours have
        big = np.clip(big + enlarge(img - shrink(big)), low, high)
    error = np.abs(shrink(big) - img)
    print(f'{name}: colour off by {100 * error.mean():.2f} % on average, {100 * np.percentile(error, 99):.2f} % at p99')
    if mask is not None:
        alpha = smoothstep(0.32, 0.68, blur(enlarge(mask), 2.0))
        if kind == 'frame':
            big, alpha = shadow_line(load(path), big, alpha)
        big = np.dstack([big, alpha])
    out = os.path.join(output, 'remaster/graph', os.path.splitext(name)[0] + '.png')
    os.makedirs(os.path.dirname(out), exist_ok=True)
    save(out, big)


def main():
    source, output = sys.argv[1], sys.argv[2]
    for name, hole in PICTURES:
        kind = 'painted' if 'background.' in name else 'frame' if 'border' in name else 'outline'
        convert(source, output, 'interface/' + name, hole, kind)


if __name__ == '__main__':
    main()
