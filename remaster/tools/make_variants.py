#!/usr/bin/python3
"""Arx remaster: other looks for objects that are placed very often, from the player's own original textures.

Only colour, dirt, damp, soot, rust and dust are laid over the normal look, layout and drawing stay in place:
no new cracks, no moved handles. The game picks one look per object, see src/graphics/ObjectLook.h:
NAME~LOOK.png is for every model with the texture, NAME~MODEL~LOOK.png for one model only.
The results contain colours of the original game art, so they are made locally and never committed or shared.

Usage: make_variants.py ORIGINAL_DIR NORMAL_DIR OUTPUT_DIR [NAME_PART ...]
NORMAL_DIR has the finished normal looks. Those it lacks are made here too and also go to OUTPUT_DIR.
"""
import os, subprocess, sys, zlib
import numpy as np

import make_textures as mt
from make_textures import LUMA, blur, sample, smoothstep


def read(path, alpha=False):
    """Like make_textures.load(), but through stdin: names with [ ] and ( ) are patterns for magick"""
    with open(path, 'rb') as file:
        data = file.read()
    size = subprocess.run(['magick', 'identify', '-format', '%w %h ', '-'], input=data, capture_output=True, check=True)
    w, h = map(int, size.stdout.split()[:2])
    kind = 'rgba' if alpha else 'rgb'
    raw = subprocess.run(['magick', '-', *([] if alpha else ['-alpha', 'off']), '-depth', '8', kind + ':-'],
                         input=data, capture_output=True, check=True)
    return np.frombuffer(raw.stdout, np.uint8).reshape(h, w, len(kind)) / 255.0


def write(path, img):
    data = (np.clip(img, 0, 1) * 255 + 0.5).astype(np.uint8)
    kind = 'rgba' if img.shape[2] == 4 else 'rgb'
    png = subprocess.run(['magick', '-size', f'{img.shape[1]}x{img.shape[0]}', '-depth', '8', kind + ':-', 'png:-'],
                         input=data.tobytes(), capture_output=True, check=True).stdout
    with open(path, 'wb') as file:
        file.write(png)


class Surface:
    """A normal look with noise and places to lay things on. u to the right and v down, 0..1"""

    def __init__(self, name, image):
        self.image = image
        self.h, self.w = image.shape[:2]
        side = 1
        while side < max(self.h, self.w):
            side *= 2
        self.source = mt.Noise(side, zlib.crc32((name + ' looks').encode()))
        self.v, self.u = np.meshgrid((np.arange(self.h) + 0.5) / self.h, (np.arange(self.w) + 0.5) / self.w, indexing='ij')
        self.lum = image @ LUMA
        self.local = blur(self.lum, self.w / 40)
        # Below its surroundings: joints and engraved lines, where dirt and dust stay
        self.deep = smoothstep(0.02, 0.45, (self.local - blur(self.lum, 1.5)) / (self.local + 0.05))
        self.raised = smoothstep(0.02, 0.5, (blur(self.lum, 1.5) - self.local) / (self.local + 0.05))

    def noise(self, key, low, high, power=1.0, angle=0.0, long=1.0):
        return self.source.get(key, low, high, power, angle, long)[:self.h, :self.w]


def grey(image, amount, tint=(1, 1, 1)):
    """Less colour, the brightness stays"""
    amount = np.asarray(amount)[..., None]
    return image + ((image @ LUMA)[..., None] * np.array(tint) - image) * amount


def lay(image, colour, amount):
    """A thin layer of dirt over the surface: the drawing below still shows"""
    return image + (np.asarray(colour) - image) * np.asarray(amount)[..., None]


UPRIGHT = np.pi / 2

# --- Plain wooden door. The boards fill the left 77 percent, the floor is at the bottom, the iron on the right


def door_worn(s):
    wood = smoothstep(0.785, 0.765, s.u)
    fibre = s.noise('worn fibre', 60, 400, 0.6, UPRIGHT, 10)
    patch = smoothstep(-1.0, 1.4, s.noise('worn patch', 2, 9, 1.0, UPRIGHT, 2.5))
    # Bleached and rubbed, most at hand height
    hand = np.exp(-((s.v - 0.55) / 0.22) ** 2)
    bare = wood * (0.35 + 0.4 * patch + 0.25 * hand)
    out = grey(s.image, 0.6 * bare, (1.06, 1.0, 0.9))
    out = out * (1 + bare * (0.20 + 0.07 * np.clip(fibre, -2, 2)))[..., None]
    return out * (1 - 0.25 * wood * s.deep)[..., None]


def door_damp(s):
    wood = smoothstep(0.785, 0.765, s.u)
    # Water has risen from the floor, higher in some boards than in others
    rise = s.v + 0.05 * s.noise('rise', 3, 12, 0.8) + 0.035 * s.noise('rise fibre', 20, 150, 0.6, UPRIGHT, 8)
    wet = wood * smoothstep(0.42, 0.88, rise)
    foot = wood * smoothstep(0.66, 1.0, rise)
    algae = foot * smoothstep(-0.9, 1.3, s.noise('algae', 6, 50, 0.9) + 0.8 * s.deep)
    out = grey(s.image, 0.25 * wood) * (1 - 0.14 * wood)[..., None]
    out = out * (1 - 0.50 * wet)[..., None]
    out = out * (1 + algae[..., None] * (np.array([0.86, 1.02, 0.70]) - 1))
    return lay(out, (0.060, 0.070, 0.040), 0.40 * algae)


def door_sooty(s):
    # Smoke gathers at the top and in the joints, hands have wiped the middle
    cloud = 0.10 * s.noise('soot', 2, 9, 1.2) + 0.03 * s.noise('soot fine', 9, 60, 1.0)
    soot = smoothstep(0.95, 0.05, s.v + cloud)
    soot = np.clip(0.30 + 0.62 * soot + 0.2 * s.deep, 0, 0.9) * (1 + 0.05 * s.noise('soot grain', 100, 420, 0.4))
    out = grey(s.image, 0.55 * soot, (1.05, 1.0, 0.94))
    return lay(out, (0.030, 0.027, 0.024), 0.68 * soot)


# --- Metal chest, two textures. In the first the lock is at the lower right, in the second the lid is in the upper half


def brass(s, name):
    return smoothstep(0.675, 0.69, s.u) * smoothstep(0.505, 0.52, s.v) if name.endswith('metal1') else np.zeros_like(s.u)


def chest_rusty(s, name):
    spots = s.noise('rust spots', 5, 40, 0.9) + 0.6 * s.noise('rust fine', 40, 260, 0.6)
    where = 0.9 * s.noise('rust where', 2, 7, 1.0) + 0.9 * blur(s.raised, 6) + 0.7 * s.deep
    where += 0.5 * smoothstep(0.55, 1.0, s.v) if name.endswith('metal1') else 0      # more near the floor
    rust = smoothstep(-0.5, 1.9, spots + where) * (1 - 0.85 * brass(s, name))
    out = s.image * (1 - 0.18 * rust)[..., None]
    lum = (out @ LUMA)[..., None]
    grain = np.clip(1 + 0.13 * s.noise('rust grain', 120, 460, 0.3), 0.6, 1.4)[..., None]
    # Dull brown, the bright rims lose their shine
    brown = np.minimum(lum, 0.20 + 0.40 * lum) * np.array([1.20, 0.86, 0.64]) * grain
    return out + (brown - out) * (0.88 * rust)[..., None]


def chest_dusty(s, name):
    top = smoothstep(0.52, 0.44, s.v) if name.endswith('metal2') else 0.12 + 0.35 * smoothstep(0.3, 0.5, s.v % 0.5)
    drift = smoothstep(-0.9, 1.3, s.noise('dust', 2, 12, 1.1) + 0.35 * s.noise('dust fine', 30, 200, 0.8))
    dust = np.clip((0.14 + 0.52 * drift) * (0.25 + 0.75 * top) + 0.22 * s.deep * (0.4 + 0.6 * top), 0, 0.62) * (1 - 0.5 * brass(s, name))
    grain = np.clip(1 + 0.07 * s.noise('dust grain', 150, 480, 0.2), 0.7, 1.3)[..., None]
    return lay(grey(s.image, 0.4 * dust), np.array([0.300, 0.272, 0.228]) * grain, dust)


# --- Barrel: staves with iron hoops, the lid above


def hoops(s):
    """The iron is purplish, the wood yellow to brown"""
    soft = blur(s.image, 5)
    return smoothstep(-0.25, 0.02, (soft[..., 2] - soft[..., 1]) / (soft @ LUMA + 0.03)) * smoothstep(0.33, 0.36, s.v)


def barrel_dark(s):
    iron = hoops(s)
    patch = smoothstep(-1.2, 1.4, s.noise('tar', 2, 10, 1.0, UPRIGHT, 2))
    out = grey(s.image, 0.30 * (1 - iron), (1.10, 0.99, 0.86))
    out = out * (1 - (1 - iron) * (0.36 + 0.16 * patch))[..., None]
    return grey(out, 0.7 * iron, (1.12, 0.98, 0.86))


def barrel_pale(s):
    iron = hoops(s)
    patch = smoothstep(-1.2, 1.4, s.noise('dry', 2, 10, 1.0, UPRIGHT, 2))
    fibre = np.clip(s.noise('dry fibre', 60, 400, 0.6, UPRIGHT, 10), -2, 2)
    wood = (1 - iron) * (0.55 + 0.35 * patch)
    out = grey(s.image, 0.95 * wood, (1.05, 1.0, 0.88)) * (1 + wood * (0.42 + 0.05 * fibre))[..., None]
    lum = (out @ LUMA)[..., None]
    rust = iron * (0.6 + 0.2 * np.clip(s.noise('hoop rust', 8, 80, 0.8), -1.5, 1.5))
    return out + (lum * np.array([1.35, 0.93, 0.68]) * 1.1 - out) * (0.8 * np.clip(rust, 0, 1))[..., None]


# --- Bare boards that a model uses all over, so dirt cannot follow top and bottom


def boards_dark(s):
    patch = smoothstep(-1.2, 1.4, s.noise('old', 2, 9, 1.0))
    out = grey(s.image, 0.35 * np.ones_like(patch), (1.08, 0.99, 0.88))
    return out * (1 - 0.32 - 0.18 * patch - 0.15 * s.deep)[..., None]


def boards_worn(s):
    patch = smoothstep(-1.2, 1.4, s.noise('rubbed', 2, 9, 1.0))
    bare = 0.45 + 0.45 * patch
    out = grey(s.image, 0.6 * bare, (1.05, 1.0, 0.91)) * (1 + 0.24 * bare)[..., None]
    return out * (1 - 0.25 * s.deep)[..., None]


# --- Stools and benches: the same boards, less strongly changed than on the large pieces


def seat_dark(s):
    out = boards_dark(s)
    return out + 0.35 * (s.image - out)


def seat_worn(s):
    out = boards_worn(s)
    return out + 0.3 * (s.image - out)


# --- Rat


def fur(original, scale):
    """The normal rat, larger: hairs run the way the painted ones do. Black in the original is see-through"""
    empty = original.max(axis=2) == 0
    # Single black pixels in the coat are painted, only larger areas are holes
    hole = blur(empty.astype(float), 1.2) > 0.6
    grown = hole
    for _ in range(3):
        near = grown.copy()
        for move, axis in ((1, 0), (-1, 0), (1, 1), (-1, 1)):
            near |= np.roll(grown, move, axis)
        grown = near & empty
    solid = np.where((empty & ~grown)[..., None], 1 / 255, original)
    big = mt.cut_out('npc_rat_base', solid, scale)
    colour, alpha = big[..., :3], big[..., 3]
    h, w = colour.shape[:2]
    lum = colour @ LUMA
    gy, gx = np.gradient(blur(lum, 0.5 * scale))
    xx, yy, xy = (blur(value, 3.0 * scale) for value in (gx * gx, gy * gy, gx * gy))
    angle = 0.5 * np.arctan2(2 * xy, xx - yy) + np.pi / 2
    side = 1
    while side < max(h, w):
        side *= 2
    noise = mt.Noise(side, zlib.crc32(b'npc_rat_base'))
    dots = noise.get('hair', side / 9, side / 2.4, power=0.1)[:h, :w]
    # Smear the dots along the coat, both ways
    y0, x0 = np.meshgrid(np.arange(h, dtype=float), np.arange(w, dtype=float), indexing='ij')
    hair = dots.copy()
    for way in (1, -1):
        y, x = y0.copy(), x0.copy()
        dy, dx = way * np.sin(angle), way * np.cos(angle)
        for _ in range(9):
            y, x = np.clip(y + dy, 0, h - 1), np.clip(x + dx, 0, w - 1)
            at = y.astype(int), x.astype(int)
            hair += dots[at]
            step = np.sin(angle[at]), np.cos(angle[at])
            same = np.where(step[0] * dy + step[1] * dx < 0, -1, 1)
            dy, dx = step[0] * same, step[1] * same
    hair /= hair.std()
    coat = coat_mask(colour)
    out = colour * np.clip(1 + (0.03 + 0.17 * coat) * hair, 0.55, 1.5)[..., None]
    return np.dstack((np.clip(out, 0, 1), alpha))


def coat_mask(image):
    """Where the rat has fur: not on the pink skin, the tail, the eye and the teeth"""
    h, w = image.shape[:2]
    v, u = np.meshgrid((np.arange(h) + 0.5) / h, (np.arange(w) + 0.5) / w, indexing='ij')
    soft = blur(image, w / 200)
    pink = (soft[..., 0] - soft[..., 1]) / (soft @ LUMA + 0.04)
    mask = smoothstep(0.34, 0.16, pink)
    mask *= 1 - smoothstep(0.70, 0.74, v) * smoothstep(0.80, 0.78, u)      # tail and mouth
    mask *= smoothstep(0.024, 0.038, np.hypot(u - 0.166, (v - 0.142) * h / w))      # eye
    return mask * (1 - smoothstep(0.62, 0.64, v) * smoothstep(0.10, 0.09, u))      # teeth


def coat(s, tint, brightness, amount):
    """Another colour of fur, hair by hair as bright as before"""
    mask = coat_mask(s.image) * amount
    lum = (s.image @ LUMA)[..., None]
    new = lum * np.array(tint) / (np.array(tint) @ LUMA) * brightness
    return s.image + (new - s.image) * mask[..., None]


def rat_brown(s):
    return coat(s, (1.22, 0.98, 0.76), 1.05, 0.85)


def rat_grey(s):
    return coat(s, (1.00, 1.00, 0.98), 1.18, 0.85)


def rat_scruffy(s):
    out = coat(s, (1.12, 1.0, 0.80), 0.95, 0.7)
    mask = coat_mask(s.image)
    clumps = s.noise('clumps', 14, 70, 0.7)
    out = out * (1 - mask * 0.48 * smoothstep(-0.2, 1.3, clumps))[..., None]      # matted and dirty
    thin = mask * smoothstep(0.6, 1.7, s.noise('thin', 5, 18, 1.0) + 0.25 * clumps)
    return lay(out, (0.29, 0.21, 0.18), 0.62 * thin)      # skin showing through


# --- Bodies: only a little fresher, drier or dustier. Skulls and loose bones can be carried, so they keep one look


def tone(s, tint, brightness, amount):
    """Another colour of the whole surface, the drawing stays"""
    new = (s.image @ LUMA)[..., None] * np.array(tint) / (np.array(tint) @ LUMA) * brightness
    return s.image + (new - s.image) * np.asarray(amount)[..., None]


def patches(s, key, low=3, high=16):
    return smoothstep(-1.0, 1.4, s.noise(key, low, high, 1.0) + 0.3 * s.noise(key + ' fine', 30, 200, 0.7))


def corpse_dry(s):
    return tone(s, (1.02, 1.0, 0.93), 1.14, 0.7 + 0.2 * patches(s, 'parched'))


def corpse_dusty(s):
    grain = np.clip(1 + 0.08 * s.noise('dust grain', 100, 420, 0.2), 0.7, 1.3)[..., None]
    dust = 0.16 + 0.3 * patches(s, 'dust', 2, 12)
    return lay(grey(s.image, 0.4 * dust), np.array([0.34, 0.31, 0.26]) * grain, dust)


def corpse_fresh(s):
    return tone(s, (1.22, 0.95, 0.76), 0.91, 0.4 + 0.25 * patches(s, 'skin'))


# --- Lever: a wooden pole with two iron bands, painted with the barrel texture. It has to stay as easy to see


def lever_grip(s):
    """The upper end of the pole, where hands take it: the two places the model has it in the texture"""
    top = smoothstep(0.23, 0.21, s.u) * smoothstep(0.62, 0.64, s.v) * smoothstep(0.76, 0.75, s.v)
    return np.maximum(top, smoothstep(0.18, 0.17, s.u) * smoothstep(0.85, 0.87, s.v))


def lever_rusty(s):
    iron = hoops(s)
    spots = patches(s, 'rust', 8, 60)
    out = grey(s.image, 0.35 * (1 - iron), (1.05, 1.0, 0.92)) * (1 - 0.07 * (1 - iron))[..., None]
    # Rust has run from the bands into the wood
    run = (1 - iron) * np.clip(blur(np.roll(iron, int(0.03 * s.h), 0), 0.012 * s.h) * 2.5, 0, 1) * (0.4 + 0.6 * spots)
    out = lay(out, (0.14, 0.078, 0.042), 0.6 * run)
    lum = (out @ LUMA)[..., None]
    rust = lum * np.array([1.32, 0.90, 0.64]) * (0.70 + 0.35 * spots)[..., None]
    return out + (rust - out) * (0.92 * iron)[..., None]


def lever_worn(s):
    iron = hoops(s)
    grip = lever_grip(s) * (1 - iron)
    rest = (1 - grip) * (1 - iron)
    out = s.image * (1 - rest * (0.10 + 0.12 * patches(s, 'grime', 4, 30)))[..., None]
    # Rubbed smooth and pale by many hands
    rubbed = grip * (0.75 + 0.25 * patches(s, 'rubbed', 10, 60))
    out = grey(out, 0.6 * rubbed, (1.10, 1.0, 0.84)) * (1 + 0.75 * rubbed)[..., None]
    return out


# --- The other lever: patterned bronze with a yellow knob


def knob(s):
    soft = blur(s.image, s.w / 200)
    return smoothstep(0.08, 0.28, (soft[..., 0] - soft[..., 2]) / (soft @ LUMA + 0.04))


def bell_rusty(s):
    spots = s.noise('rust spots', 5, 40, 0.9) + 0.6 * s.noise('rust fine', 40, 240, 0.6)
    rust = smoothstep(-0.6, 1.5, spots + 0.8 * s.deep) * (1 - 0.8 * knob(s))
    lum = (s.image @ LUMA)[..., None]
    grain = np.clip(1 + 0.14 * s.noise('rust grain', 100, 420, 0.3), 0.6, 1.4)[..., None]
    brown = 0.85 * lum * np.array([1.38, 0.90, 0.62]) * grain
    return s.image + (brown - s.image) * (0.85 * rust)[..., None]


def bell_worn(s):
    gold = knob(s)
    # Old dark metal, what hands touch is bright
    out = grey(s.image, 0.6 * (1 - gold), (1.06, 1.0, 0.90))
    out = out * (1 - (1 - gold) * (0.09 + 0.08 * patches(s, 'tarnish')) - 0.12 * s.deep)[..., None]
    return out * (1 + 0.18 * gold + 0.07 * s.raised)[..., None]


# --- Portcullis


def gate_rusty(s):
    spots = s.noise('rust spots', 5, 40, 0.9) + 0.7 * s.noise('rust fine', 40, 260, 0.6)
    low = 0.6 * smoothstep(0.5, 1.0, s.v)
    rust = smoothstep(-1.3, 1.4, spots + 0.8 * s.deep + low)
    lum = (s.image @ LUMA)[..., None]
    grain = np.clip(1 + 0.16 * s.noise('rust grain', 120, 460, 0.3), 0.6, 1.4)[..., None]
    # Bright iron loses its shine, it must not glow orange
    brown = np.minimum(0.018 + 1.05 * lum, 0.16 + 0.36 * lum) * np.array([1.55, 0.90, 0.56]) * grain
    return s.image + (brown - s.image) * (0.9 * rust)[..., None]


def gate_dark(s):
    out = grey(s.image, 0.75, (0.98, 1.0, 1.03))
    return out * (1 - 0.13 - 0.1 * patches(s, 'black') - 0.08 * s.deep)[..., None]


# --- Mouse: a tiny texture, dark fur with red eyes


def mouse_fur(s):
    soft = blur(s.image, s.w / 100)
    red = (soft[..., 0] - soft[..., 1]) / (soft @ LUMA + 0.04)
    return smoothstep(0.85, 0.55, red)


def mouse(tint, brightness):
    def look(s):
        return tone(s, tint, brightness, 0.85 * mouse_fur(s))
    return look


CHEST = {'chest_metal~rusty': chest_rusty, 'chest_metal~dusty': chest_dusty}
# Textures where half the size is enough
SMALL = ('item_skull', 'item_bone_bassin', 'item_corpse', 'fixinter_l6_portcullis', '[wood]_table', '(wood)_gobelin_bed',
         '(wood) door')
LOOKS = {
    '[wood]_light_door': {'light_door~worn': door_worn, 'light_door~damp': door_damp, 'light_door~sooty': door_sooty},
    'fixinter_chest_metal1': CHEST,
    'fixinter_chest_metal2': CHEST,
    'fixinter_barrel': {'barrel~dark': barrel_dark, 'barrel~pale': barrel_pale,
                        'lever~rusty': lever_rusty, 'lever~worn': lever_worn},
    '[wood]_human_dirt_planks': {'chest_1~dark': boards_dark, 'chest_1~worn': boards_worn},
    '(wood)_waggon': {'door_goblin_light~dark': boards_dark, 'door_goblin_light~worn': boards_worn},
    'item_skull': {'corpse~dry': corpse_dry, 'corpse~dusty': corpse_dusty, 'corpse~fresh': corpse_fresh},
    'item_bone_bassin': {'corpse~dry': corpse_dry, 'corpse~dusty': corpse_dusty, 'corpse~fresh': corpse_fresh},
    'item_corpse': {'corpse~dry': corpse_dry, 'corpse~dusty': corpse_dusty, 'corpse~fresh': corpse_fresh},
    'fixinter_bell': {'timed_lever~rusty': bell_rusty, 'timed_lever~worn': bell_worn},
    '[wood]_table': {'seat_stool1~dark': seat_dark, 'seat_stool1~worn': seat_worn},
    '(wood)_gobelin_bed': {'seat_bench1~dark': seat_dark, 'seat_bench1~worn': seat_worn},
    '(wood) door': {'porticullis~dark': gate_dark, 'porticullis~rusty': gate_rusty},
    'fixinter_l6_portcullis': {'dark': gate_dark, 'rusty': gate_rusty},
    'npc_mice': {'mice~brown': mouse((1.30, 1.05, 0.70), 1.16), 'mice~grey': mouse((1.0, 1.0, 1.0), 1.10),
                 'mice~dark': mouse((1.05, 1.0, 0.97), 0.68)},
    'npc_rat_base': {'rat_base~brown': rat_brown, 'rat_base~grey': rat_grey, 'rat_base~scruffy': rat_scruffy},
}


def normal(name, source):
    """The normal look with the recipe of make_textures.py, for textures it has not been used on yet"""
    file = next(f for f in sorted(os.listdir(source)) if os.path.splitext(f)[0] == name)
    original = read(os.path.join(source, file))
    if name == 'npc_rat_base':
        return fur(original, 4)
    h, w = original.shape[:2]
    side = 1
    while side < max(h, w):
        side *= 2
    if name == 'npc_mice':
        # Too few pixels for the recipes: smooth, with fine hair
        t = (np.arange(side * 8) + 0.5) / 8 - 0.5
        big = np.clip(sample(original, *np.meshgrid(t, t, indexing='ij')), 0, 1)
        hair = mt.Noise(side * 8, zlib.crc32(name.encode())).get('hair', 30, 100, 0.2, UPRIGHT, 4)
        return big * np.clip(1 + 0.13 * hair, 0.7, 1.35)[..., None]
    # These are small in the game: half the size of make_textures.py is enough and saves video memory
    scale = 512 // side if name in SMALL else 1024 // side if side >= 128 else 512 // side
    # Black is see-through in bitmaps
    if file.endswith('.bmp') and (original.max(axis=2) < 4 / 255).mean() > 0.005:
        return mt.cut_out(name, original, scale)
    square = np.pad(original, ((0, side - h), (0, side - w), (0, 0)), 'edge')
    return mt.carve(name, square, scale)[0][:h * scale, :w * scale]


def small(name, image):
    """Looks of large textures on small or thin things at half size, four times less video memory"""
    if name not in SMALL or max(image.shape[:2]) <= 512:
        return image
    h, w, c = image.shape
    return image.reshape(h // 2, 2, w // 2, 2, c).mean((1, 3))


def main():
    source, ready, target, parts = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
    os.makedirs(target, exist_ok=True)
    for name, looks in LOOKS.items():
        if parts and not any(part in name for part in parts):
            continue
        path = os.path.join(ready, name + '.png')
        if os.path.exists(path):
            image = read(path, alpha=True)
            if image[..., 3].min() > 0.999:
                image = image[..., :3]
        else:
            image = normal(name, source)
            write(os.path.join(target, name + '.png'), image)
            print(name, 'normal')
        surface = Surface(name, image[..., :3])
        for look, make in looks.items():
            out = make(surface, name) if looks is CHEST else make(surface)
            if image.shape[2] == 4:
                out = np.dstack((out, image[..., 3]))
            write(os.path.join(target, f'{name}~{look}.png'), small(name, out))
            print(name, look, 'brightness %+.0f%%' % (100 * ((out[..., :3] @ LUMA).mean() / surface.lum.mean() - 1)))


if __name__ == '__main__':
    main()
