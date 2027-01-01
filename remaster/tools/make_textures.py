#!/usr/bin/python3
"""Arx remaster: carve detailed stone textures from the player's own original game textures.

The original gives the plan (joints, flecks, colours, moss, stains) and its grit; relief and everything finer
than its pixels are generated here. No lines are detected or drawn, so nothing turns into a crack that was not one.
The results contain colours of the original game art, so they are made locally and never committed or shared.

Wood and rope get grain along their lines, metal gets scratches, dents and rust.
Plain see-through textures (black in a bitmap) are only enlarged, with a smooth cut in the alpha channel.

Usage: make_textures.py [--height] [--height-alpha] ORIGINAL_DIR OUTPUT_DIR [NAME_PART ...]
=NAME instead of NAME_PART takes only the texture with exactly this name. For all textures at once see make_all.py.
"""
import os, subprocess, sys, zlib
import numpy as np

# Leave the machine to the player: low priority and only the upper half of the threads, unless already limited
if len(os.sched_getaffinity(0)) > 4 and len(os.sched_getaffinity(0)) == os.cpu_count():
    os.nice(19)
    os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[os.cpu_count() // 2:])

LUMA = np.array([0.2126, 0.7152, 0.0722])


def load(path):
    info = subprocess.run(['magick', 'identify', '-format', '%w %h', path], capture_output=True, text=True, check=True)
    w, h = map(int, info.stdout.split()[:2])
    raw = subprocess.run(['magick', path, '-alpha', 'off', '-depth', '8', 'rgb:-'], capture_output=True, check=True)
    return np.frombuffer(raw.stdout, np.uint8).reshape(h, w, 3) / 255.0


def save(path, img):
    data = (np.clip(img, 0, 1) * 255 + 0.5).astype(np.uint8)
    layout = 'rgba:-' if img.shape[2] == 4 else 'rgb:-'
    subprocess.run(['magick', '-size', f'{img.shape[1]}x{img.shape[0]}', '-depth', '8', layout, path],
                   input=data.tobytes(), check=True)


def blur(img, sigma):
    """Gaussian blur, edges repeat the border pixel"""
    r = max(1, int(sigma * 3 + 0.5))
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    k /= k.sum()
    for axis in (0, 1):
        n = img.shape[axis]
        pad = [(0, 0)] * img.ndim
        pad[axis] = (r, r)
        p = np.pad(img, pad, 'edge')
        size = n + 2 * r
        shape = [1] * img.ndim
        shape[axis] = -1
        f = np.fft.rfft(p, size, axis=axis) * np.fft.rfft(np.roll(np.pad(k, (0, size - len(k))), -r)).reshape(shape)
        img = np.take(np.fft.irfft(f, size, axis=axis), range(r, r + n), axis=axis)
    return img


def sample(img, y, x, wrap=(False, False)):
    """Sharp cubic (Catmull-Rom) lookup at pixel positions, edges repeat, or wrap around (down, across)"""
    h, w = img.shape[:2]
    y0, x0 = np.floor(y).astype(int), np.floor(x).astype(int)
    fy, fx = y - y0, x - x0

    def weights(t):
        return ((-t ** 3 + 2 * t ** 2 - t) / 2, (3 * t ** 3 - 5 * t ** 2 + 2) / 2,
                (-3 * t ** 3 + 4 * t ** 2 + t) / 2, (t ** 3 - t ** 2) / 2)
    out = 0
    for i, wy in enumerate(weights(fy)):
        for j, wx in enumerate(weights(fx)):
            yi = (y0 + i - 1) % h if wrap[0] else np.clip(y0 + i - 1, 0, h - 1)
            xi = (x0 + j - 1) % w if wrap[1] else np.clip(x0 + j - 1, 0, w - 1)
            part = img[yi, xi]
            weight = wy * wx
            out = out + part * (weight[..., None] if img.ndim == 3 else weight)
    return out


def smoothstep(a, b, x):
    t = np.clip((x - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


class Noise:
    """Noise that repeats at the texture border and is the same for every texture there, so tiles still join"""

    def __init__(self, size, seed):
        self.size, self.seed = size, seed
        t = (np.arange(size) + 0.5) / size
        edge = np.minimum(t, 1 - t)
        inner = smoothstep(0.0, 0.09, np.minimum(edge[:, None], edge[None, :]))
        self.inner = np.sqrt(inner)
        self.border = np.sqrt(1 - inner)

    def _field(self, seed, low, high, power, angle, long):
        rng = np.random.default_rng(seed)
        f = np.fft.rfft2(rng.standard_normal((self.size, self.size)))
        fy = np.fft.fftfreq(self.size)[:, None] * self.size
        fx = np.fft.rfftfreq(self.size)[None, :] * self.size
        # long > 1 draws the noise out into streaks running at this angle
        r = np.hypot(fx * np.sin(angle) - fy * np.cos(angle), (fx * np.cos(angle) + fy * np.sin(angle)) * long)
        f *= np.where((r >= low) & (r <= high), 1 / np.maximum(r, 1) ** power, 0)
        n = np.fft.irfft2(f, (self.size, self.size))
        return n / n.std()

    def get(self, key, low, high, power=1.0, angle=0.0, long=1.0):
        """Noise between low and high waves per texture, a higher power means smoother, standard deviation 1"""
        base = zlib.crc32(key.encode())
        return (self._field(base, low, high, power, angle, long) * self.border
                + self._field(base ^ self.seed, low, high, power, angle, long) * self.inner)


def shrink(img, k):
    """Average down to the size of the original"""
    h, w = img.shape[0] // k, img.shape[1] // k
    return img.reshape((h, k, w, k) + img.shape[2:]).mean((1, 3))


# Plaster walls and timber framing named as wood: no grain of our own across the plaster, no relief
PLASTER = ('aliciaroom_mur', 'aliciaroom_plinthe', 'aliciaroom_poutres', 'human_roughcast')
# Rope twisted both ways: no one grain direction to draw along
ROPE = ('dissid_[wood]_construct02', 'dissid_[wood]_construct05')
# Canvas: a plain weave, one thread for each pixel of the original
CANVAS = ('_[fabric]_tent',)
# Wooden panels carved all over
CARVED_WOOD = ('[wood]_human_ornament', '[wood]_human_priest')


def material(name):
    if any(part in name for part in PLASTER):
        return 'stone'
    if '[fabric]_floor' in name:      # hides painted on stone flags
        return 'stone'
    for kind, words in (('wood', ('wood', 'barrel', 'table', 'item_torch', 'lightdoor')),
                        ('metal', ('metal', 'rust', 'iron', 'gob_door', 'heavydoor', '_weel')), ('fabric', ('fabric',))):
        if any(word in name for word in words):
            return kind
    return 'stone'


# Framed pieces: the outer part (share of the width on each side) has its grain upright
FRAMED = {'(wood)_piece03': 0.14}
# Built from boards, with nails and iron bands: grain along the boards, no pits, the iron stays round
PLANKS = ('(wood) door', '(wood) burned', '(wood)_board', '(wood)_gobelin', '[wood]', '[woodl]', 'barrel', 'table', 'lightdoor')
# Emblems stay as in the original, only enlarged smoothly: left, top, right, bottom as shares of the picture
KEEP = {'l3_dissid_[iron]_ground01': (0.22, 0.12, 0.76, 0.87),
        '[stone]_human_roof': (0.5, 0.5, 1.1, 1.1), '[stone]_human_various2': (-0.1, -0.1, 0.5, 0.5),
        # carved figures, creatures and heads are not redrawn
        '[stone]_human_pattern1': (-0.1, -0.1, 1.1, 0.49), '[stone]_human_wall22': (0.27, -0.1, 1.1, 1.1),
        '[wood]_human_priest1': (0.48, 0.11, 0.74, 0.89), '[wood]_human_priest': (0.17, 0.13, 0.83, 0.87),
        '[wood]_human_ornament': (0.12, 0.59, 0.49, 0.9), 'l5_snake_[stone]_floor07': (0.24, 0.23, 0.76, 0.77),
        'l3_human_[stone]_wall05': (0.22, 0.33, 0.78, 0.95), 'l5_human_[stone]_wall14': (0.22, 0.33, 0.78, 0.95),
        'l3_human_[stone]_wall10': (0.22, 0.25, 0.78, 0.85), 'l5_human_[stone]_wall05': (0.22, 0.25, 0.78, 0.85),
        'l3_dissid_[metal]_ground01': (0.28, 0.1, 0.72, 0.9), 'l3_dissid_[stone]_wall11': (0.25, 0.03, 0.73, 0.95),
        'l3_dissid_[stone]_wall14': (0.24, 0.01, 0.74, 0.97), 'l3_dissid_[stone]_wall32': (0.02, 0.08, 0.98, 0.88),
        'l3_dissid_[stone]_wall42': (-0.1, 0.24, 1.1, 0.7), 'l3_dissid_[stone]_arc01': (-0.1, -0.1, 0.22, 0.34),
        'l3_dissid_[fabric]_tent04': (0.33, 0.14, 0.7, 0.93), 'l3_bumker_[stone]_wall02': (-0.1, -0.1, 1.1, 0.53),
        'l3_caves_[metal]_wall02': (-0.1, 0.62, 1.1, 1.1), 'l3_caves_[metal]_wall03': (-0.1, -0.1, 1.1, 1.1),
        # reliefs with figures and stones with writing, whole or from the edge of the carving on
        **dict.fromkeys(('l3_human_[stone]_ground03', 'l3_human_[stone]_ground04', 'l3_human_[stone]_wall17',
                         'l3_human_[stone]_wall28', 'l4_human_[stone]_wall16', 'l4_human_[stone]_wall29',
                         'l4_human_[stone]_wall30', 'l4_human_[stone]_wall31', 'l5_human_[stone]_ground03',
                         'l5_human_[stone]_ground08', 'l5_human_[stone]_wall20', 'l7_human_[stone]_wall07'), (-0.1, -0.1, 1.1, 1.1)),
        **dict.fromkeys(('l1_temple_[stone]_wall10', 'l1_temple_[stone]_wall12', 'l1_temple_[stone]_wall13', 'l1_temple_[stone]_wall14',
                         'l1_temple_[stone]_wall15', 'l1_temple_[stone]_wall16', 'l1_temple_[stone]_wall23', 'l1_temple_[stone]_wall24',
                         'l5_snake_[stone]_statue01', 'l4_ylside_[stone]_wall05', 'l4_ylside_[stone]_wall08',
                         'l1_temple_[stone]_wall25', 'l4_ylside_[stone]_wall11', 'l4_ylside_[stone]_ground08', 'l5_snake_[stone]_statue04',
                         'l6_ratmen_[metal]_frize04', 'l7_dwarf_[stone]_wall33', 'l7_dwarf_[stone]_wall34'), (-0.1, -0.1, 1.1, 1.1)),
        **dict.fromkeys(('l7_mines_[stone]_wall03', 'l7_mines_[stone]_wall04'), (0.16, 0.2, 0.84, 0.64)),
        **dict.fromkeys(('l4_ylside_[stone]_wall10', 'l4_ylside_[stone]_wall15', 'l4_ylside_[stone]_wall16', 'l4_ylside_[stone]_wall22'), (-0.1, -0.1, 1.1, 0.64)),
        'l4_ylside_[stone]_wall29': (-0.1, -0.1, 1.1, 0.62), 'l4_ylside_[stone]_ground07': (0.3, 0.24, 0.8, 0.84),
        'l4_ylside_[stone]_ground06': (0.28, 0.3, 0.76, 0.76), 'l1_temple_[stone]_wall09': (-0.1, -0.1, 1.1, 0.56),
        'l1_temple_[stone]_wall11': (0.3, 0.03, 1.1, 0.56), 'l6_ratmen_[metal]_frize06': (-0.1, 0.46, 1.1, 1.1),
        'l3_human_[stone]_wall27': (-0.1, 0.22, 1.1, 1.1), 'l6_human_[rock]_wall12': (-0.1, -0.1, 1.1, 0.46),
        'l7_human_[stone]_wall05': (0.17, -0.1, 0.83, 1.1),
        'l3_caves_[stone]_wall_fakegod': (-0.1, -0.1, 1.1, 1.1), 'l3_caves_[stone]_ground01': (-0.1, -0.1, 1.1, 1.1)}


def keep(name, original, colour, scale):
    """Put the untouched original back over the emblem, with a soft rim"""
    if name not in KEEP:      # exact names: priest and priest1 have their own
        return colour
    h, w = colour.shape[:2]
    y, x = np.meshgrid((np.arange(h) + 0.5) / h, (np.arange(w) + 0.5) / w, indexing='ij')
    left, top, right, bottom = KEEP[name]
    inside = np.minimum(np.minimum(x - left, right - x), np.minimum(y - top, bottom - y))
    mask = smoothstep(-0.02, 0.02, inside)[..., None]
    t = (np.arange(max(h, w)) + 0.5) / scale - 0.5
    plain = np.clip(sample(original, *np.meshgrid(t[:h], t[:w], indexing='ij')), 0, 1)
    return colour * (1 - mask) + plain * mask


def grain_angle(lum):
    """The direction most lines of the original run in"""
    gy, gx = np.gradient(blur(lum, 1.0))
    return 0.5 * np.arctan2(2 * (gx * gy).mean(), (gx * gx - gy * gy).mean()) + np.pi / 2


def board_angle(lum):
    """Whether boards run level (0) or upright, and how clearly (0.2..1).
    Every place has the same say, or a few iron bands outvote the wood"""
    gy, gx = np.gradient(blur(lum, 0.6))
    limit = np.median(np.hypot(gx, gy)) + 1e-6
    level, upright = np.minimum(np.abs(gy), limit).mean(), np.minimum(np.abs(gx), limit).mean()
    clear = np.clip((max(level, upright) / min(level, upright) - 1) / 0.06, 0.2, 1)
    return (0.0 if level > upright else np.pi / 2), clear


def streaks(noise, name, key, angle, low, high, long):
    """Streaked noise along the planks or strands"""
    out = noise.get(f'{key} {angle:.2f}', low, high, power=0.7, angle=angle, long=long)
    for part, width in FRAMED.items():
        if part in name:
            t = (np.arange(noise.size) + 0.5) / noise.size
            frame = smoothstep(width + 0.005, width - 0.005, np.minimum(t, 1 - t))[None, :]
            upright = noise.get(f'{key} upright', low, high, power=0.7, angle=np.pi / 2, long=long)
            out = out * (1 - frame) + upright * frame
    return out


def straight_marks(dark):
    """How much a dark mark (0..1) stands out all along a straight line: joints do, pits and stains do not"""
    dark = blur(dark, 0.7)
    length = max(dark.shape[1] // 4, 14)
    steps = np.arange(length) - length // 2
    out = np.zeros(dark.shape)
    for angle in np.arange(24) * np.pi / 24:
        dy, dx = np.sin(angle), np.cos(angle)
        moves = [(round(t * dy), round(t * dx)) for t in steps]
        parts = np.array([np.roll(dark, move, (0, 1)) for move in moves])
        line = parts.mean(axis=0)
        beside = np.mean([np.roll(line, (round(k * dx), round(-k * dy)), (0, 1)) for k in (-6, -5, -4, 4, 5, 6)], axis=0)
        line = np.minimum(line - beside, 0.35 + np.sort(parts, axis=0)[length // 6])       # no wide gaps
        out = np.maximum(out, np.max([np.roll(line, move, (0, 1)) for move in moves], axis=0))
    return out


def relief_map(height, scale):
    """The height field as 0..1 for real relief: joints lowest, block faces highest, corners a little worn"""
    small = shrink(blur(height, 0.6 * scale), scale)       # joints are as wide as pixels of the original
    dark = np.maximum(blur(small, 3.0) - small, 0)
    low, high = np.percentile(dark, (76, 95))
    real = smoothstep(0.42, 0.6, straight_marks(np.clip(dark / max(high, 1e-6), 0, 1)))
    # Pits and stains stay shallow, joints keep their faint stretches
    joint = real * smoothstep(0.3 * low, 0.6 * high + 1e-6, dark) + (1 - real) * 0.15 * smoothstep(low, 1.5 * high + 1e-6, dark)
    t = [(np.arange(n) + 0.5) / scale - 0.5 for n in height.shape]
    joint = np.clip(sample(blur(joint, 0.9), *np.meshgrid(*t, indexing='ij')), 0, 1)
    # Edges of the blocks are rounded; where joints meet is a corner, the face beside it is rubbed down
    joint = smoothstep(0.05, 0.8, joint)
    edge = blur(joint, 1.8 * scale) * (1 - joint)
    corner = smoothstep(0.25, 0.55, blur(joint, 2.5 * scale)) * (1 - joint)
    fine = np.clip(blur(height, 1.5) - blur(height, 1.0 * scale), -0.6, 0.6)
    return np.clip(0.93 - 0.85 * joint - 0.4 * edge - 0.15 * corner + 0.08 * fine, 0, 1)


# Trodden earth, gravel and mud: every pixel of the original is a crumb or pebble of its own. No block edges,
# soft low relief, much fine grit, matte
EARTH = ('troll_[sand]_ground', '[soil]_', 'gobel_[soil]', 'bumker_[mud]', 'bumker_[wet]', 'dissid_[wet]', 'dissid_[mud]',
         'l3_caves_[stone]_ground', 'human_[sand]_ground',
         'caves_[gravel]_', 'ratmen_[sand]_', 'ratmen_[gravel]_', 'temple_[stone]_ground')
# Flags between gravel: speckles half calmed, joints stay
HALF_ROUGH = ('gobru_(sand)_ground', 'gobru_(sand)_rails', 'gobru_(stone)_ground',
              'gobel_[stone]_floor06', 'gobel_[stone]_floor07')
# Loose gravel on dry earth, drawn stone by stone, the same on every tile of the family. For each texture what is not
# gravel: outlines in pixels of a 64 px picture. 'flags' stay as carved, 'gravel' names the only gravel places
# instead, 'burnt' and 'moss' are found by their colour and lie over the gravel, 'rails' are dark iron
def box(left, top, right, bottom):
    return ((left, top), (right, top), (right, bottom), (left, bottom))


GRAVEL = {
    'l2_gobru_(sand)_ground01': {}, 'l2_gobru_(sand)_ground03': {}, 'l2_gobru_(sand)_ground04': {},
    'l2_gobru_(sand)_ground02': {'flags': (((20, 24), (22, 19), (27, 15.5), (35, 14.5), (42, 16), (46, 21), (48, 27),
                                            (46, 34), (40, 38), (31, 39), (24, 36), (20, 30)),)},
    'l2_gobru_(sand)_ground05': {'flags': (((9, 9), (23, 11), (30, 16), (26, 24), (25, 37), (16, 38), (7, 35), (6, 27),
                                            (8, 15)),
                                           ((39, 35), (57, 37), (60, 40), (57, 56), (39, 56), (37, 46)))},
    'l2_gobru_(sand)_ground06': {'flags': (((17, 16), (45.5, 16), (45.5, 41), (24, 41), (17, 28)),)},
    'l2_gobru_(sand)_ground07': {'flags': (box(0, 0, 64, 32), box(34.5, 18, 54, 37))},
    'l2_gobru_(sand)_ground08': {'flags': (box(-2, -2, 66, 10.5), box(-2, 49, 66, 66))},
    'l2_gobru_(sand)_ground09': {'burnt': True},
    'l2_gobru_(sand)_ground10': {'moss': True},
    'l2_gobru_(sand)_ground11': {'moss': True},
    'l2_gobru_(sand)_ground12': {'moss': True, 'flags': (((49, -2), (66, -2), (66, 24), (57, 29), (52, 19)),
                                                         ((50, 14), (55, 17), (43, 44), (37, 41)))},
    'l2_gobru_(sand)_rails01': {'rails': (box(5, -2, 13.5, 66), box(49.5, -2, 58.5, 66))},
    'l2_gobru_(sand)_rails02': {'rails': (((1.5, 66), (3, 49), (9, 35), (20, 21), (33, 11), (48, 5), (66, 3),
                                           (66, 13), (50, 15), (38, 20), (28, 29), (18.5, 42), (13, 53), (11.5, 66)),)},
    'l2_gobru_(sand)_rails03': {'rails': (box(4.5, 17, 13.5, 66), box(51, 37, 60, 66))},
    'l2_gobel_[stone]_floor06': {'flags': (box(-2, -2, 66, 12.5), box(-2, 51, 66, 66))},
    'l2_gobel_[stone]_floor07': {'flags': (box(-2, -2, 66, 13), box(-2, 12, 34, 31), box(59, 12, 66, 31),
                                           ((37, 17), (55, 21), (52, 38), (34, 33)))},
    'l2_gobru_(stone)_ground01': {'flags': (((4, 5), (18, 5), (19, 32), (8, 32), (4, 13)), box(22, 8, 47, 32),
                                            ((50, 9), (60, 9), (62, 20), (62, 37), (55, 37), (48, 27)),
                                            ((18, 35), (49, 35), (55, 41), (55, 53), (48, 56), (20, 56), (18, 45)),
                                            box(19, -2, 31, 6))},
    'l2_gobru_(stone)_ground02': {'flags': (box(29, 7, 66, 25), box(10, 25, 41, 54), box(41, 24, 66, 49))},
    'l2_gobru_(stone)_ground03': {'flags': (((6, 8), (24, 8), (30, 15), (50, 16), (54, 24), (57, 40), (52, 50),
                                             (45, 52), (30, 44), (22, 40), (14, 40), (7, 49), (1, 49), (6, 29)),)},
    'l2_gobru_(stone)_ground04': {'flags': (box(32, -2, 66, 41), box(1, 41, 19, 56), box(48, 41, 63, 56))},
    'l2_gobru_(stone)_ground05': {'gravel': (box(27, 3, 54, 22),
                                             ((-2, 40), (8, 48), (16, 52), (30, 54), (34, 66), (-2, 66)))},
    'l2_gobru_(stone)_ground06': {'gravel': (((-2, 24), (28, 24), (29, 46), (36, 66), (-2, 66)),)},
    'l2_gobru_(stone)_ground07': {'gravel': (((-2, 32), (18, 32), (17, 50), (15, 58), (-2, 58)),
                                             ((51, 33), (66, 33), (66, 58), (54, 54)), box(-2, 58.5, 66, 66))},
    'l2_gobru_(stone)_ground08': {'gravel': (((16, 33), (33, 33), (38, 30), (48, 30), (48, 56), (33, 56), (32, 48),
                                              (16, 43)), box(-2, 60, 66, 66))},
    'l2_gobru_(stone)_ground10': {'gravel': (box(-2, 16.5, 45, 31.5), box(-2, 32.8, 66, 66))},
}
# Raw layered rock: no block edges either, and no sponge of pits
ROCK = ('troll_[stone]_wall', 'dragon_[stone]_ground', 'troll_[stone]_ground', 'troll_[stone]_step', 'caves_[stone]_',
        '_ground_caves_wet', 'caves_rock', 'l4_dwarf_[stone]_', 'human_dwarf',
        '[stone]_rock', 'dissid_[stone]_roc', 'l6_human_[rock]', 'l7_human_[rock]',
        'l7_cave_[stone]_', 'l6_ratmen_[stone]_', 'l7_mines_[stone]_ground', 'l7_dwarf_[rubble]_',
        'l4_human_[stone]_wall24', 'l4_human_[stone]_wall25', 'l4_human_[stone]_wall26', 'bumker_[stone]_stalactite') + tuple(
    # the same family has laid stone as well
    f'l7_dwarf_[stone]_ground{n}' for n in ('15', '16', '17', '18', '40', '41', '42')) + tuple(
    f'l1_temple_[stone]_wall{n}' for n in ('01', '02', '03', '07', '19', '20', '21', '22', 'flsh')) + tuple(
    f'l3_{kind}_[stone]_wall{n}' for kind, numbers in (
        ('bumker', ('07', '08', '09', '10', '11')), ('dissid', ('06', '11', '13', '16', '17', '21', '27', '28', '31', '34', '35', '38', '39'))) for n in numbers) + tuple(
    f'l3_dissid_[stone]_ground{n}' for n in ('03', '04', '05', '06', '07', '08', '11', '18'))
# Ice has its own recipe. In the transitions ('tran') it covers only the bluish parts, rock the rest
ICE = ('[ice]',)
# Bare cave floor: grainy, not pitted like a sponge
BARE = ('dragon_[stone]_ground', '[ice]_tran', 'caves_[stone]_ground')
# Rough by itself: keeps all its speckles, but gets no pits of ours on top
PLAIN = ('temple_[stone]_wall01', 'temple_[stone]_wall02', 'temple_[stone]_wall03')
# Polished marble and cast ornament: smooth, nothing eaten into them
SMOOTH = ('[marble]', '_frize', '_telel', '[fabric]_floor', 'snake_[stone]', '[stone]_human_ornament',
          '[stone]_human_pattern', '[stone]_human_wall22', '_human_[bone]_', 'human_[rock]_wall06', 'human_[rock]_wall13',
          'human_[rock]_wall16', '[flesh]', '[bark]', 'temple_[stone]_wall08', 'temple_[stone]_wall17',
          'temple_[stone]_wall18', 'temple_[stone]_wall26') + tuple(f'l{k}_human_[stone]_ground0{n}' for k in (6, 7) for n in range(3, 9)) + CARVED_WOOD + tuple(
    # columns, arches, round windows and friezes of the crypt stone
    f'l{level}_human_[stone]_{part}' for level, parts in (
        (3, ('ceiling03', 'wall03', 'wall06', 'wall07', 'wall08', 'wall09', 'wall11', 'wall24')),
        (5, ('ceiling03', 'wall03', 'wall06', 'wall07', 'wall08', 'wall09', 'wall11', 'wall17'))) for part in parts)
# Painted rough stone, speckled all over: the speckles are moss and dirt, only the cracks have depth
ROUGH = ('gobru_(stone)_ceiling',)


def tiles(original):
    """Whether the original runs on across its borders (down, across): the step there is like any other"""
    lum = original @ LUMA
    return tuple(np.abs(x[0] - x[-1]).mean() < 1.5 * np.median(np.abs(np.diff(x, axis=0)).mean(1)) for x in (lum, lum.T))


def crack_mask(lum):
    """Where the dark marks are cracks: long connected runs, not single speckles"""
    soft = blur(lum, 0.7)
    dark = soft < 0.76 * blur(lum, 4.0)
    h, w = dark.shape
    seen, mask = np.zeros_like(dark), np.zeros(dark.shape)
    for start in zip(*np.nonzero(dark)):
        if seen[start]:
            continue
        seen[start], run = True, [start]
        for y, x in run:      # grows while being walked
            for near in ((y + i, x + j) for i in (-1, 0, 1) for j in (-1, 0, 1)):
                if 0 <= near[0] < h and 0 <= near[1] < w and dark[near] and not seen[near]:
                    seen[near] = True
                    run.append(near)
        ys, xs = zip(*run)
        if max(max(ys) - min(ys), max(xs) - min(xs)) >= w // 9:
            mask[ys, xs] = 1
    return np.clip(blur(mask, 0.6) * 1.6, 0, 1)


# Speckled all over: single dark pixels stay soft shading, only connected dark lines and larger shadows get depth.
# Without this the specks turn into hard black holes, like a sponge
SOFT = ('[stone]_human_', '[stone]_dwarf_wall', 'gobel_[stone]_arch', 'gobel_[stone]_ceiling', 'troll_[stone]_ground',
        'troll_[stone]_step', 'troll_[stone]_niche', 'caves_[stone]_', '_ground_caves_wet', 'l4_dwarf_[stone]', 'map126',
        'l3_human_[stone]', 'l5_human_[stone]', '[stone]_rock', '[stone]_natural', 'stone ruin', 'stone 4 ') + PLASTER


def shadows(lum):
    """Where the dark of the original is a line or a larger shadow, not a speck, 0..1"""
    dark = blur(lum, 0.9) < 0.74 * blur(lum, 4.0)
    h, w = dark.shape
    seen, mask = np.zeros_like(dark), np.zeros(dark.shape)
    for start in zip(*np.nonzero(dark)):
        if seen[start]:
            continue
        seen[start], run = True, [start]
        for y, x in run:      # grows while being walked
            for near in ((y + i, x + j) for i in (-1, 0, 1) for j in (-1, 0, 1)):
                if 0 <= near[0] < h and 0 <= near[1] < w and dark[near] and not seen[near]:
                    seen[near] = True
                    run.append(near)
        ys, xs = zip(*run)
        if max(max(ys) - min(ys), max(xs) - min(xs)) >= max(w // 10, 7):
            mask[ys, xs] = 1
    return np.clip(blur(mask, 0.7) * 1.7, 0, 1)


def calm(original):
    """Turns dark speckles into soft colour variation, keeps cracks and patches of colour"""
    lum = original @ LUMA
    local = blur(lum, 2.5)
    around = blur(original, 2.0)
    speck = smoothstep(0.12, 0.55, np.abs(lum - local) / np.maximum(local, 0.02))[..., None]
    even = original * (1 - 0.75 * speck) + around * 0.75 * speck
    soft = 0.8 * even + 0.2 * blur(even, 0.8)
    soft *= (blur(lum, 4.0) / np.maximum(blur(soft @ LUMA, 4.0), 0.02))[..., None]
    mask = crack_mask(lum)[..., None]
    return np.clip(original * mask + soft * (1 - mask), 0, 1)


def gravel(name, original, scale, keep=None):
    """Small rounded stones of many sizes lying on dry earth, their places and colours from the original.
    keep: where something else lies (0..1); returns also the stones and shadows that reach over its edge"""
    h, w = original.shape[:2]
    noise = Noise(w * scale, zlib.crc32(name.encode()))
    rng = np.random.default_rng(zlib.crc32(name.encode()))
    other = np.random.default_rng(zlib.crc32(name.encode()) + 1)
    over, cast = np.zeros((h * scale, w * scale)), np.zeros((h * scale, w * scale))
    t = (np.arange(w * scale) + 0.5) / scale - 0.5
    y, x = np.meshgrid(t, t, indexing='ij')
    soft = blur(original, 1.6)
    out = np.clip(sample(soft, y, x, (True, True)), 0, 1) * 0.78
    out *= np.clip(1 + 0.09 * noise.get('soil', w * 0.8, w * 3, power=0.5)
                   + 0.06 * noise.get('clods', w / 5, w / 1.5), 0.75, 1.25)[..., None]
    wy, wx = (0.13 * noise.get(f'edge {a}', w / 8, w / 1.8, power=0.8) for a in 'yx')
    soil = out.copy()
    pale = 1.25 * (soft @ LUMA)

    step = 1.55
    cells = int(round(w / step))
    step = w / cells
    stones = [((i + rng.uniform(0.1, 0.9)) * step, (j + rng.uniform(0.1, 0.9)) * step,
               step * (rng.uniform(0.85, 1.2) if rng.random() < 0.07 else rng.uniform(0.26, 0.62)))
              for i in range(cells) for j in range(cells) if rng.random() < 0.72]
    rng.shuffle(stones)
    S = w * scale
    for cy, cx, r in stones:
        at = int(cy) % h, int(cx) % w
        tint = (0.55 * original[at] + 0.45 * soft[at]) * rng.uniform(0.85, 1.04)
        tint = tint * min(1.0, pale[at] / max(tint @ LUMA, 0.01))
        faces = rng.uniform(0, 2 * np.pi) + np.arange(5) * 2 * np.pi / 5 + rng.uniform(-0.35, 0.35, 5)
        sides = rng.uniform(0.75, 1.05, 5)
        angle, long = rng.uniform(0, np.pi), rng.uniform(1.0, 1.45)
        reach = int((r * long + 0.9) * scale) + 1
        rows = np.arange(int((cy + 0.5) * scale) - reach, int((cy + 0.5) * scale) + reach)
        cols = np.arange(int((cx + 0.5) * scale) - reach, int((cx + 0.5) * scale) + reach)
        box = np.ix_(rows % S, cols % S)
        dy = (rows[:, None] + 0.5) / scale - 0.5 - cy + wy[box]
        dx = (cols[None, :] + 0.5) / scale - 0.5 - cx + wx[box]

        def dist(dy, dx):
            u = dx * np.cos(angle) + dy * np.sin(angle)
            v = dy * np.cos(angle) - dx * np.sin(angle)
            u, v = u / long, v * long ** 0.5
            flat = np.max([(u * np.cos(a) + v * np.sin(a)) / k for a, k in zip(faces, sides)], axis=0)
            return (0.25 * np.hypot(u, v) + 0.75 * flat) / r
        d = dist(dy, dx)
        part = out[box]
        shadow = smoothstep(1.35, 0.8, dist(dy - 0.3 * r, dx - 0.08 * r))
        part = part * (1 - 0.42 * shadow)[..., None]
        cover = smoothstep(1.0 + 0.2 / (r * 4), 1.0 - 0.2 / (r * 4), d)[..., None]
        dome = np.clip(d, 0, 1)
        light = 1 - (0.48 * dy / r + 0.14 * dx / r) * dome + 0.22 * (0.6 - dome ** 2)
        out[box] = part * (1 - cover) + np.clip(tint * light[..., None], 0, 1) * cover
        if keep is not None:      # some stones near the edge of a flag lie on it
            here = keep[int((cy + 0.5) * scale) % S, int((cx + 0.5) * scale) % S]
            if 0.03 < here and other.random() < 0.3 * min(1.0, 2.5 * (1 - here)):
                over[box] = np.maximum(over[box], cover[..., 0])
                cast[box] = np.maximum(cast[box], shadow)

    # Earth lies on the stones too, in patches, and as crumbs
    dirt = np.maximum(smoothstep(0.1, 1.5, noise.get('dirt', w / 7, w / 1.6, power=0.9)) * 0.75,
                      smoothstep(1.2, 1.9, noise.get('crumbs', w, w * 2.5, power=0.3)) * 0.8)
    out += (soil * 1.08 - out) * dirt[..., None]
    out *= np.clip(1 + 0.06 * noise.get('grain', w * 1.2, w * 3.5, power=0.4)
                   + 0.04 * noise.get('pocks', w / 1.5, w * 1.5), 0.82, 1.18)[..., None]
    # Scaled down to the size of the original it has its brightness and no more contrast than it
    small = shrink(out, scale)
    want, have = blur(original, 1.5), blur(small, 1.5)
    out *= np.clip(sample((want + 0.003) / (have + 0.003), y, x, (True, True)), 0.7, 1.5)
    for _ in range(2):
        small = shrink(out, scale)
        mean = small.mean((0, 1))
        f = min(1.0, 0.98 * (original @ LUMA).std() / (small @ LUMA).std())
        out = np.clip(mean + (out - mean) * f, 0, 1)
    return out if keep is None else (out, over, cast)


def outline_mask(outlines, size, noise, rough=1.0):
    """The outlines filled, with ragged edges, 0..1"""
    t = (np.arange(size) + 0.5) * 64 / size
    y, x = np.meshgrid(t, t, indexing='ij')
    ragged = (rough * (0.45 * noise.get(f'rim {a}', 12, 40) + 0.18 * noise.get(f'rim fine {a}', 40, 110)) for a in 'yx')
    y, x = (v + r for v, r in zip((y, x), ragged))
    return 1 - np.prod([holes((points,), y, x) for points in outlines], axis=0) if outlines else np.zeros((size, size))


def filled(original, taken):
    """The original with other gravel pixels of its own where something else lies, for colour and brightness"""
    rng = np.random.default_rng(1)
    free = np.argwhere(~taken)
    out = original.copy()
    for y, x in np.argwhere(taken):
        for _ in range(40):      # from near by if possible, so light and colour stay local
            at = (y + rng.integers(-14, 15)) % taken.shape[0], (x + rng.integers(-14, 15)) % taken.shape[1]
            if not taken[at]:
                break
        else:
            at = tuple(free[rng.integers(len(free))])
        out[y, x] = original[at]
    return out


def iron(name, original, scale):
    """Old rail iron: the smooth shape of the original with rust and fine grain, nothing that breaks its outline"""
    size = original.shape[1] * scale
    noise = Noise(size, zlib.crc32(name.encode()))
    t = (np.arange(size) + 0.5) / scale - 0.5
    out = np.clip(sample(blur(original, 0.6), *np.meshgrid(t, t, indexing='ij')), 0, 1)
    rust = 0.14 * noise.get('rail rust', 8, 40, power=1.0) + 0.13 * noise.get('rail grain', 50, 170, power=0.3)
    return np.clip(out * np.clip(1 + rust, 0.65, 1.35)[..., None], 0, 1)


def lay_gravel(name, original, scale, carved):
    """Gravel wherever the texture is gravel, and what lies on it in the shape of the original"""
    spec = GRAVEL[name]
    if not spec:
        return gravel(name, original, scale)
    # Larger originals are averaged down first, so the stones are the same size on every tile
    k = original.shape[1] // 64
    original, scale = shrink(original, k), scale * k
    size = 64 * scale
    noise = Noise(size, zlib.crc32(name.encode()))
    if 'gravel' in spec:
        flags = 1 - outline_mask(spec['gravel'], size, noise)
    else:
        flags = outline_mask(spec.get('flags', ()) + spec.get('rails', ()), size, noise, 0.3 if 'rails' in spec else 1.0)
    soft = blur(original, 1.5)
    lum = np.maximum(soft @ LUMA, 0.02)
    patch = np.zeros((64, 64))
    if 'burnt' in spec:
        patch = smoothstep(0.17, 0.10, blur(original, 2.0) @ LUMA)
    if 'moss' in spec:
        patch = smoothstep(-0.04, 0.09, (soft[..., 1] - soft[..., 0]) / lum) * (1 - shrink(flags, scale))
    t = (np.arange(size) + 0.5) / scale - 0.5
    y, x = np.meshgrid(t, t, indexing='ij')
    taken = (shrink(flags, scale) > 0.3) | (patch > 0.25)
    source = filled(original, taken)
    out, over, cast = gravel(name, source, scale, keep=np.clip(blur(flags, 1.5 * scale), 0, 1))

    if patch.any():
        here = np.clip(sample(patch, y, x), 0, 1) + 0.18 * noise.get('patch rim', 10, 60)
        here = smoothstep(0.15, 0.85, here)[..., None]
        # The gravel takes on the colour and darkness of the patch
        tint = (blur(original, 1.5) + 0.004) / (blur(source, 1.5) + 0.004)
        out = out * (1 + (np.clip(sample(tint, y, x), 0.2, 1.3) - 1) * here)
        if 'moss' in spec:      # soft cushions, a few stones still showing through
            cushion = smoothstep(-0.6, 0.9, noise.get('cushion', 7, 30)) * 0.75
            out = out + (carved - out) * (here * cushion[..., None])

    # Earth lies on the edge, and single stones with their shadow
    near = smoothstep(0.02, 0.3, 1 - blur(flags, 1.2 * scale))
    earth = smoothstep(0.4, 1.6, noise.get('edge earth', 10, 50)) * near * 0.7
    if 'rails' in spec:
        over, cast, earth = over * 0.8, cast * 0.8, earth * 0.8
    top = flags * (1 - np.maximum(over, earth))
    under = carved * (1 - 0.35 * cast * (1 - over))[..., None]
    out = out * (1 - top[..., None]) + under * top[..., None]
    return np.clip(out, 0, 1)


def ice(name, original, scale):
    """Layered ice with frost: crisp, matte, the colours of the original and no cracks it doesn't have"""
    h, w = original.shape[:2]
    size = w * scale
    noise = Noise(size, zlib.crc32(name.encode()))
    wraps = tiles(original)
    t = (np.arange(size) + 0.5) / scale - 0.5
    y, x = np.meshgrid(t, t, indexing='ij')
    # Broken edges instead of square pixels: the lookup moves a little, in small angular steps
    wy, wx = (0.17 * noise.get(f'ice warp {a}', w / 4, w / 1.2, power=1.4) + 0.05 * noise.get(f'ice fray {a}', w / 1.2, w * 2)
              for a in 'yx')
    base = np.clip(sample(original, y + wy, x + wx, wraps), 0, 1)
    lum = base @ LUMA
    base = np.clip(base * (1 + 0.3 * (lum - blur(lum, 0.7 * scale)) / np.maximum(lum, 0.1))[..., None], 0, 1)
    lum = base @ LUMA
    local = blur(lum, 2.5 * scale)
    relief = np.clip((blur(lum, 0.35 * scale) - local) / (local + 0.1), -0.6, 0.6)

    angle = grain_angle(original @ LUMA)      # the way the ice has run
    layers = noise.get('ice layers', w / 10, w / 1.6, power=0.8, angle=angle, long=7)
    grain = noise.get('ice grain', w * 1.0, w * 3.5, power=0.4)
    height = relief * 0.8 + 0.07 * layers + 0.010 * grain
    gy, gx = np.gradient(blur(height, 0.9) * scale)
    out = base * np.clip(1 + 0.2 * gx + 0.45 * gy, 0.72, 1.25)[..., None]
    out *= (1 + 0.035 * np.clip(layers, -2, 2) + 0.02 * np.clip(grain, -2, 2))[..., None]

    light = np.percentile(original.reshape(-1, 3), 96, axis=0)

    # Frost: tiny crystals in drifts, mostly on what stands out
    drift = noise.get('frost drift', 3, 14, power=1.2) + 2.0 * relief
    crystals = smoothstep(1.1, 2.0, noise.get('frost', w * 1.5, size * 0.4, power=0.1) + 0.55 * drift)
    out += (np.maximum(light, out) - out) * (0.3 * crystals)[..., None]

    # From a distance exactly the colours of the original
    want = blur(original, 0.7)
    have = blur(shrink(np.clip(out, 0, 1), scale), 0.7)
    out *= np.clip(sample((want + 0.003) / (have + 0.003), y, x, wraps), 0.7, 1.4)
    return np.clip(out, 0, 1)


def ice_cover(original, scale):
    """Where a transition is ice: bluish or white rather than brownish, 0..1"""
    soft = blur(original, 1.2)
    blue = (soft[..., 2] - soft[..., 0]) / np.maximum(soft @ LUMA, 0.05)
    t = [(np.arange(n * scale) + 0.5) / scale - 0.5 for n in original.shape[:2]]
    return smoothstep(-0.09, 0.04, sample(blue, *np.meshgrid(*t, indexing='ij')))[..., None]


def carve(name, original, scale, painted=1.0):
    """Returns the new texture and its height field (in pixels of the original, higher is nearer).
    painted: strength of the light painted into the relief, less where the game lights the height itself"""
    rough_stone = any(part in name for part in ROUGH)
    if rough_stone:
        original = calm(original)
    elif any(part in name for part in HALF_ROUGH + BARE) and not any(part in name for part in EARTH):
        original = 0.4 * original + 0.6 * calm(original)
    w = original.shape[1]
    size = w * scale
    noise = Noise(size, zlib.crc32(name.encode()))

    # The original itself is the plan: joints, flecks, stains. Its square pixels are broken into
    # irregular grains by moving the lookup a little at random, so straight joints stay straight.
    t = (np.arange(size) + 0.5) / scale - 0.5
    y, x = np.meshgrid(t, t, indexing='ij')
    wy = noise.get('warp y', w / 6, w / 1.5) * 0.22 + noise.get('fray y', w / 1.5, w * 1.6) * 0.14
    wx = noise.get('warp x', w / 6, w / 1.5) * 0.22 + noise.get('fray x', w / 1.5, w * 1.6) * 0.14
    steady = {'stone': 1.0, 'wood': 0.6, 'fabric': 0.6, 'metal': 0.35}[material(name)]   # keep rivets round
    # Carved wood and small plates with rivets get a calmer surface: no stone-like pits, soft rims
    planks = any(part in name for part in PLANKS) and 'troll_[wood]_pillar' not in name      # bark, not boards
    planks = planks and not any(part in name for part in CARVED_WOOD)
    carved = material(name) == 'wood' and not planks and not any(part in name for part in FRAMED)
    plate = material(name) == 'metal' and w <= 64
    if plate:
        steady = 0.08
    if planks:
        steady = 0.3
    if any(part in name for part in SMOOTH):      # carved or cast, the edges are not broken
        steady = 0.1
    earth = any(part in name for part in EARTH)
    rock = any(part in name for part in ROCK)
    if earth:
        steady = 0.6
    flags = any(part in name for part in HALF_ROUGH)
    if flags or any(part in name for part in BARE):
        steady = 0.45
    wy, wx = wy * steady, wx * steady
    if earth or flags or any(part in name for part in BARE):       # rounded crumbs, not frayed like lichen
        wy, wx = blur(wy, 0.2 * scale), blur(wx, 0.2 * scale)
        at = y + wy, x + wx
    else:
        at = y + wy, x + wx
    base = np.clip(sample(original, *at, tiles(original)), 0, 1)
    soft = any(part in name for part in SOFT)
    lines = np.clip(sample(shadows(original @ LUMA), *at, tiles(original)), 0, 1) if soft else 1
    if any(part in name for part in BARE):      # the pebbles and pits of the original, with their own edges
        detail = base - blur(base, 0.55 * scale)
        if soft:      # the light side of every pebble, the dark side only along lines and shadows
            detail = np.where(detail > 0, 0.6 * detail, detail * lines[..., None])
        base = np.clip(base + 0.7 * detail, 0, 1)
    lum = base @ LUMA
    if soft:      # a single dark pixel becomes a shallow, soft mark
        hollow = np.maximum(blur(lum, 0.6 * scale) - lum, 0) * (1 - lines)
        base = np.clip(base * (1 + 0.45 * hollow / np.maximum(lum, 0.04))[..., None], 0, 1)
        lum = base @ LUMA
    # Crisper dark marks; light marks stay soft, or it looks like a sharpening filter
    edge = (lum - blur(lum, 0.6 * scale)) / np.maximum(lum, 0.04)
    base = np.clip(base * (1 + np.where(edge < 0, 0.35 * lines, 0.08) * edge * (0 if carved or plate else 1))[..., None], 0, 1)
    if carved or plate:
        base = blur(base, (0.28 if plate else 0.22) * scale)
    lum = base @ LUMA

    # Where the original is dark or light compared to around it, the stone is deep or raised
    local = blur(lum, 3.0 * scale)
    relief = np.clip((blur(lum, 0.3 * scale) - local) / (local + 0.05), -0.8, 0.6)
    # Stains like blood lie flat on the stone
    red = (base[..., 0] - base[..., 1]) / np.maximum(lum, 0.04)
    stain = smoothstep(0.55, 0.95, blur(red, 0.4 * scale))
    relief *= 1 - 0.7 * stain
    if soft:
        relief = np.where(relief < 0, relief * (0.45 + 0.55 * lines), relief)

    # Detail finer than the pixels of the original: coarse grain, small pits and chips,
    # more of them in the dark places, never evenly spread
    grain = noise.get('grain', w * 0.8, size * 0.45, power=0.8)
    rough = noise.get('rough', w / 10, w / 1.5, power=1.4)
    patch = noise.get('patch', 3, 14)
    worn = np.clip(1 + 0.45 * noise.get('worn', 2, 9), 0.35, 1.5)   # some stone rough, some rubbed smooth
    dark = smoothstep(0.03, 0.4, -relief)
    pits = smoothstep(1.5, 2.3, noise.get('pits', w * 0.6, w * 2.2) + dark * 0.9 + patch * 0.35) * (1 - 0.6 * stain)
    chips = smoothstep(1.3, 1.9, noise.get('chips', w / 5, w / 1.6) + dark * 0.7 + patch * 0.3) * (1 - 0.6 * stain)

    # Hard little flakes and pores with sharp edges, for the close look
    flakes = np.tanh(2.5 * noise.get('flakes', w * 1.2, w * 3, power=0.3))
    pores = smoothstep(1.1, 2.0, noise.get('pores', w * 1.5, size * 0.45, power=0.2) + dark * 0.8 - 0.25)

    # Each material has its own fine surface; the stone's pits and grain are weaker on the others
    kind = material(name)
    stony = {'stone': 1.0, 'wood': 0.35, 'metal': 0.4, 'fabric': 0.3}[kind]
    pits, chips, pores = pits * stony, chips * stony, pores * stony
    grain, rough, flakes = grain * stony, rough * stony, flakes * stony
    if carved or plate:
        pits, chips, pores, flakes = pits * 0, chips * 0, pores * 0, flakes * 0
        grain, rough = grain * 0.4, rough * 0.4
    if planks:
        pits, chips, pores, flakes = pits * 0, chips * 0, pores * 0, flakes * 0
    depth = 1.3     # how much the light and dark of the original stand out as relief
    if rough_stone:
        depth, pits, chips, pores, flakes = 0.55, pits * 0, chips * 0, pores * 0.15, flakes * 0.5
        grain, rough = grain * 2.0, rough * 0.8
    if any(part in name for part in HALF_ROUGH):
        depth, pits, chips, pores = 0.7, pits * 0, chips * 0, pores * 0.2
    if rock:
        depth, pits, pores = 1.1, pits * 0.3, pores * 0.4
    if any(part in name for part in BARE + PLAIN) and not earth:
        depth, pits, chips, pores, flakes = 0.9, pits * 0, chips * 0.3, pores * 0, flakes * 0.5
        grain, rough = grain * 0.7, rough * 0.8
    if earth:
        depth, pits, chips, pores = 0.4, pits * 0, chips * 0, pores * 0.2
        grain, flakes, rough = grain * 0.9, flakes * 0.5, rough * 0.4
    smooth = any(part in name for part in SMOOTH)
    if smooth:
        depth, pits, chips, pores, flakes = 0.8, pits * 0, chips * 0, pores * 0, flakes * 0.3
        grain, rough = grain * 0.4, rough * 0.4
    if soft:      # no pits of our own beside those the original has
        pits, chips, pores, flakes = pits * 0.2, chips * 0.5, pores * 0.2, flakes * 0.6
    extra = 0
    tone = 1
    if kind in ('wood', 'fabric'):
        angle, clear = board_angle(original @ LUMA) if kind == 'wood' else (grain_angle(original @ LUMA), 1)
        fibre = streaks(noise, name, 'fibre', angle, w / 3, w * (1.3 if carved else 2.0), 16 if carved else 9)
        splits = smoothstep(1.5, 2.4, -streaks(noise, name, 'split', angle, w / 6, w / 1.5, 12))
        if any(part in name for part in ROPE):
            clear = 0
        fibre, splits = fibre * clear, splits * clear
        extra = fibre * (0.05 if carved else 0.09) - splits * (0.2 if carved else 0.45)
        tone = (1 + (0.07 if carved else 0.09) * np.clip(fibre, -2, 2)) * (1 - (0.15 if carved else 0.3) * splits)
        if any(part in name for part in CANVAS):
            # Threads that go over and under each other, each a little thicker or thinner than the next
            across, down = np.pi * (x + 0.5), np.pi * (y + 0.5)
            over = np.sin(across + np.pi / 2) * np.sin(down + np.pi / 2)
            weave = np.maximum(np.abs(np.sin(across)) * (1 + over), np.abs(np.sin(down)) * (1 - over)) - 1
            uneven = np.clip(1 + 0.35 * noise.get('thread', w / 8, w / 2), 0.2, 1.8)
            extra, tone = 0.10 * weave * uneven, 1 + 0.07 * weave * uneven
    elif kind == 'metal':
        # Scratches in a few directions, dents, and rust that has eaten small holes
        scratch = 0
        for i, angle in enumerate((0.3, 1.25, 2.4)):
            line = noise.get(f'scratch {i}', w / 3, w * 2.5, power=0.3, angle=angle, long=22)
            here = smoothstep(0.3, 1.4, noise.get(f'where {i}', 3, 12))
            scratch = np.maximum(scratch, smoothstep(2.0, 3.0, line) * here)
        dents = smoothstep(0.8, 2.2, noise.get('dents', w / 16, w / 5))
        rust = smoothstep(0.0, 1.4, noise.get('rust', 3, w / 6, power=1.4))
        holes = smoothstep(0.9, 1.8, noise.get('holes', w / 2, w * 2, power=0.3)) * rust
        if plate:
            holes, dents = holes * 0.15, dents * 0.4
        if smooth:
            holes, dents, scratch, rust = holes * 0, dents * 0, scratch * 0.5, rust * 0.3
        extra = -scratch * 0.2 - dents * 0.5 - holes * 0.25
        warm = 0.12 * rust * np.clip(noise.get('rust grain', w / 3, w * 2), -2, 2)
        tone = (1 + 0.35 * scratch) * (1 - 0.2 * holes) * (1 + warm)

    if material(name) != 'stone':     # the stone set was approved without this
        grain, flakes, pores = grain * worn, flakes * worn, pores * np.minimum(worn, 1.2)

    # Height in pixels of the original, lit mostly from above like the painted light of the originals
    height = relief * depth + rough * 0.13 + grain * 0.045 - pits * 0.35 - chips * 0.25
    height += (flakes * 0.05 - pores * 0.09) * (1 - 0.6 * stain) + extra
    gy, gx = np.gradient(blur(height, 1.3) * scale)
    shade = painted * (0.24 * gx + 0.58 * gy)
    shade = np.clip(1 + np.where(shade > 0, 0.6, 1.0) * shade, 0.55, 1.3)
    surface = shade * (1 - 0.30 * pits) * (1 - 0.12 * chips) * (1 + 0.05 * grain) * (1 - 0.18 * pores) * tone
    out = base * surface[..., None]
    if earth:       # grit in the colour too, as the flat light alone would leave the crumbs smooth
        out *= np.clip(1 + 0.025 * grain + 0.02 * flakes, 0.85, 1.15)[..., None]

    # From a distance it has to look exactly like the original
    want = blur(original, 0.6)
    ratio = np.clip((want + 0.003) / (blur(shrink(out, scale), 0.6) + 0.003), 0.6, 1.7)
    out *= np.clip(sample(ratio, y, x), 0.6, 1.7)
    out *= (1 - (0.08 if carved or plate else 0.12 if earth else 0.27) * smoothstep(0.15, 0.55, -relief) * (1 - stain))[..., None]
    # Thin bright flecks and rims are spread out and dimmed, unevenly, some nearly gone
    lum = out @ LUMA
    glint = np.maximum(lum - blur(lum, 0.8 * scale), 0) / np.maximum(lum, 0.03)
    dim = np.clip(0.2 + 0.18 * noise.get('glint', w / 6, w / 2), 0, 0.42)
    fade = 1 - dim * np.minimum(glint, 0.6)
    fade /= np.maximum(blur(lum * fade, 2.0 * scale), 1e-4) / np.maximum(blur(lum, 2.0 * scale), 1e-4)   # same brightness
    if carved:
        fade = fade ** 2.2                                                # low rims on carvings
    out *= (fade if kind != 'metal' else 1 - 0.4 * (1 - fade))[..., None]     # metal keeps its glints

    # Blocks bulge a little: joints and hollows are wide and deep, the edges beside them are bevelled
    body = blur(relief, 1.1 * scale) * (0 if earth else 1.0 if rock else 1.6 if rough_stone else 3.0)
    by, bx = np.gradient(body * scale)
    out *= np.clip(1 + painted * (0.05 * bx + 0.12 * by), 0.9, 1.1)[..., None]

    if soft:      # outside lines and shadows no spot is much darker than the original around it
        ref = np.clip(sample(blur(original, 0.5), y, x, tiles(original)), 0, 1) @ LUMA
        floor = (0.73 - 0.25 * lines) * ref
        out = np.clip(out, 0, 1)
        out += (np.maximum(floor - out @ LUMA, 0) * 0.6)[..., None]      # added, so near black keeps its hue
        out *= min((original @ LUMA).mean() / max((np.clip(out, 0, 1) @ LUMA).mean(), 1e-4), 1.06)
    if any(part in name for part in PLASTER):      # bare plaster has next to no contrast: our grain must not add any
        small = shrink(np.clip(out, 0, 1), scale)
        mean = small.mean((0, 1))
        f = min(1.0, (original @ LUMA).std() / max((small @ LUMA).std(), 1e-4))
        out = mean + (out - mean) * f
    return np.clip(out, 0, 1), height + body


# Grids, chains and cobwebs with a plain shape. Other see-through textures stay as they are for now
CUT_OUT = ('(stone)_gridl02', '[rusty]_grid01', 'human_blacksmith', 'dwarf_grid', 'prison_[iron]_chain01',
           'prison_[stone]_chain01', '[fabric]_spide', 'spider_web', '(stone)_metal05', '(stone_metal04')


# Square holes of a straight grid: cut closer to the pixels, or the corners go round
SHARP = ('(stone)_gridl02',)
# Holes with long slanted edges, which the pixel stairs make wobble: their outlines, in pixels of the original
OUTLINES = {'l1_prison_(stone)_metal05': (
    ((27, 29.7), (39, 42), (38, 47), (38, 50), (37, 55), (18, 55), (18, 45), (19, 42.5), (20.3, 39.5), (23, 34.5),
     (25, 31.3)),
    ((58, 11), (66, 11), (66, 25), (59, 25), (59, 26), (56, 26), (49, 13.8), (49.3, 13), (52, 12)))}


def holes(outlines, y, x):
    """Coverage around polygonal holes: 0 inside, 1 outside, with a rim a quarter of an original pixel wide"""
    alpha = 1.0
    for points in outlines:
        near, inside = np.inf, False
        for (ax, ay), (bx, by) in zip(points, points[1:] + points[:1]):
            dx, dy = bx - ax, by - ay
            t = np.clip(((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy), 0, 1)
            near = np.minimum(near, np.hypot(x - ax - t * dx, y - ay - t * dy))
            if dy:
                inside = inside ^ (((ay > y) != (by > y)) & (x < ax + (y - ay) * dx / dy))
        alpha = alpha * smoothstep(-0.125, 0.125, np.where(inside, -near, near))
    return alpha


def cut_out(name, original, scale):
    """Larger see-through texture with a smooth cut in the alpha channel; black in the original is see-through"""
    edge = 4
    padded = np.pad(original, ((edge, edge), (edge, edge), (0, 0)), 'edge')
    solid = padded.max(axis=2) > 0
    # Spread the colour of the rims outwards, so no black (or other) fringe shows along the cut
    colour, known = padded * solid[..., None], solid.copy()
    while not known.all() and known.any():
        total, count = 0, 0
        for move in ((0, 1), (0, -1), (1, 0), (-1, 0)):
            near = np.roll(known, move, (0, 1))
            total = total + np.roll(colour, move, (0, 1)) * near[..., None]
            count = count + near
        new = ~known & (count > 0)
        colour[new] = total[new] / count[new][..., None]
        known |= new

    h, w = padded.shape[:2]
    y, x = np.meshgrid((np.arange(h * scale) + 0.5) / scale - 0.5, (np.arange(w * scale) + 0.5) / scale - 0.5,
                       indexing='ij')
    big = np.clip(sample(colour, y, x), 0, 1)
    # The pixel stairs are rounded off. The threshold keeps as much covered as before, so thin threads
    # do not get thinner, also not in the smaller copies the game uses in the distance
    soft = blur(np.repeat(np.repeat(solid, scale, 0), scale, 1).astype(float),
                (0.2 if any(part in name for part in SHARP) else 0.45) * scale)
    inside = slice(edge * scale, -edge * scale)
    big, soft = big[inside, inside], soft[inside, inside]
    level = min(np.quantile(soft, 1 - solid[edge:-edge, edge:-edge].mean()), 0.47)
    alpha = smoothstep(level - 0.09, level + 0.09, soft)
    if name in OUTLINES:      # y and x count from pixel centres, the outlines from pixel corners
        alpha = holes(OUTLINES[name], y[inside, inside] - edge + 0.5, x[inside, inside] - edge + 0.5)

    # Fine grain like on the other materials, only in the brightness
    side = 1
    while side < max(big.shape[:2]):
        side *= 2
    noise = Noise(side, zlib.crc32(name.encode()))
    size = side // scale
    grain = 0.035 * noise.get('grain', size * 0.8, side * 0.3, power=0.6) + 0.035 * noise.get('rough', size / 8, size / 1.5)
    big = big * np.clip(1 + grain[:big.shape[0], :big.shape[1]], 0.85, 1.15)[..., None]
    return np.dstack((np.clip(big, 0, 1), alpha))


def cut_stone(name):
    """Whether a texture gets height for real relief; layered rock, earth, wood and metal stay flat"""
    return material(name) == 'stone' and not any(part in name for part in
                                                 EARTH + ROCK + ICE + HALF_ROUGH + PLASTER + ('sand', 'dirt', 'mud'))


def main():
    flags = ('--height', '--height-alpha')
    args = [a for a in sys.argv[1:] if a not in flags]
    source, target, parts = args[0], args[1], args[2:]
    os.makedirs(target, exist_ok=True)
    for file in sorted(os.listdir(source)):
        name, ext = os.path.splitext(file)
        if ext.lower() not in ('.jpg', '.bmp', '.png') or (parts and not any(p[1:] == name if p[0] == '=' else p in name for p in parts)):
            continue
        original = load(os.path.join(source, file))
        h, w = original.shape[:2]
        # Black is see-through in bitmaps: grids, chains, webs and torn cloth stay as they are
        holes = ext.lower() == '.bmp' and (original.max(axis=2) < 4 / 255).mean() > 0.005
        see_through = holes or any(word in name for word in ('grid', 'chain', 'grass'))
        if see_through and not any(part in name for part in CUT_OUT):
            print('skipped, see-through:', name)
            continue
        # Object textures need not be square: work on a square with the edges repeated, then cut it back
        side = 1
        while side < max(h, w):
            side *= 2
        scale = 1024 // side if side >= 128 else 512 // side
        if see_through:
            save(os.path.join(target, name + '.png'), cut_out(name, original, scale))
            print(name, f'{w}x{h} -> {w * scale}x{h * scale}, see-through')
            continue
        square = np.pad(original, ((0, side - h), (0, side - w), (0, 0)), 'edge')
        deep = '--height-alpha' in sys.argv and cut_stone(name)
        if name in GRAVEL:
            height = np.zeros((side * scale, side * scale))
            rails = 'rails' in GRAVEL[name]
            carved = (iron if rails else lambda *a: carve(*a)[0])(name, square, scale) if GRAVEL[name] else None
            colour = lay_gravel(name, square, scale, carved)
        elif any(part in name for part in ICE) and 'tran' not in name:
            colour, height = ice(name, square, scale), np.zeros((side * scale, side * scale))
        else:
            colour, height = carve(name, square, scale, 0.65 if deep else 1.0)
            if any(part in name for part in ICE):
                cover = ice_cover(square, scale)
                colour = colour * (1 - cover) + ice(name, square, scale) * cover
        colour, height = colour[:h * scale, :w * scale], height[:h * scale, :w * scale]
        colour = keep(name, original, colour, scale)
        if deep:
            colour = np.dstack((colour, relief_map(height, scale)))
        save(os.path.join(target, name + '.png'), colour)
        if '--height' in sys.argv:
            # middle grey is the surface, one step of the original's pixels is a quarter of the range
            save(os.path.join(target, name + '.height.png'), np.repeat(0.5 + height[..., None] / 4, 3, axis=2))
        print(name, f'{w}x{h} -> {w * scale}x{h * scale}')


if __name__ == '__main__':
    main()
