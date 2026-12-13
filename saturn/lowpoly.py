#!/usr/bin/env python3
# Simplified character models, generated at build time from the decomp's (which come from the
# ROM, so the output stays out of git): sm64/build/us/actors/<group>.c, the group's own source
# plus the new display lists and the table of those they replace (_lowpoly_patch() in
# sat_main.c points the geo layouts at them): group14 (Koopa) and common0 (Goombas).
#
# Koopa's head: its eyes, the skin round them and its nostrils are small clamped textures over
# a head whose texture coordinates run far past them (up to ~120 texels on 32), so the
# renderer cut most of its triangles against the texture's edges every frame (draw_clamped(),
# ~12 ms of the slave at the start of Koopa the Quick's race). A triangle that only ever shows
# one color of its texture (clamped edges included) becomes a lit color triangle: the lights
# times that color, as the N64 modulates the texture by the shade. 85 of the head's 102 are;
# the 17 that show the eyes or the nostrils keep their texture.
#
# The Goomba's head is its face texture (clamped) over the whole head, most of it past the
# texture's edges: 55 of its 70 triangles only show the edge's brown and become lit triangles.
#
#   python3 saturn/lowpoly.py            (from the repository's root; build_objs.sh runs it)
import math
import os
import re
import struct
import sys
import zlib

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sm64')

# ---- Decomp sources ----
VTX_RE = re.compile(r'\{\{\{\s*(-?\d+),\s*(-?\d+),\s*(-?\d+)\},\s*(\d+),\s*\{\s*(-?\d+),\s*(-?\d+)\},\s*'
                    r'\{(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+)\}\}\}')


def parse(path):
    """A model.inc.c: vertex arrays, lights, display lists (as commands and arguments)"""
    src = open(path).read()
    vtx, dls, lights = {}, {}, {}
    for m in re.finditer(r'static const Vtx (\w+)\[\] = \{(.*?)\n\};', src, re.S):
        vtx[m.group(1)] = [dict(pos=tuple(int(x) for x in g[0:3]), tc=(int(g[4]), int(g[5])),
                                c=tuple(int(x, 16) for x in g[6:10])) for g in (v.groups() for v in VTX_RE.finditer(m.group(2)))]
    for m in re.finditer(r'const Lights1 (\w+) = gdSPDefLights1\((.*?)\);', src, re.S):
        lights[m.group(1)] = tuple(int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', m.group(2)))
    for m in re.finditer(r'const Gfx (\w+)\[\] = \{(.*?)\n\};', src, re.S):
        cmds = []
        for line in m.group(2).split('\n'):
            line = re.sub(r'//.*$', '', line).strip()
            if not line:
                continue
            mm = re.match(r'(\w+)\((.*)\),?$', line)
            if not mm:
                raise SystemExit('lowpoly.py: cannot read "%s"' % line)
            args = [a.strip() for a in re.split(r',(?![^(]*\))', mm.group(2))] if mm.group(2).strip() else []
            cmds.append((mm.group(1), args))
        dls[m.group(1)] = cmds
    return vtx, lights, dls


def walk(dls, vtx, name, state=None, out=None):
    """A display list's triangles: their vertices and the texture, tile size and lights they use"""
    if state is None:
        state = dict(tex=None, tile=(32, 32), texon=False, light=None, slots=[None] * 16)
        out = []
    for cmd, args in dls[name]:
        if cmd in ('gsSPDisplayList', 'gsSPBranchList'):
            walk(dls, vtx, args[0], state, out)
            if cmd == 'gsSPBranchList':
                break
        elif cmd == 'gsSPEndDisplayList':
            break
        elif cmd == 'gsDPSetTextureImage':
            state['tex'] = args[3]
        elif cmd == 'gsDPSetTileSize':
            size = [int(re.match(r'\(?\s*(\d+)\s*-\s*1\)?', a).group(1)) for a in args[3:5]]
            state['tile'] = tuple(size)
        elif cmd == 'gsSPTexture':
            state['texon'] = args[4] == 'G_ON'
        elif cmd == 'gsSPLight' and args[1] == '1':
            state['light'] = args[0][1:].split('.')[0] if args[0].startswith('&') else None
        elif cmd == 'gsSPVertex':
            for k in range(int(args[1])):
                state['slots'][int(args[2]) + k] = vtx[args[0]][k]
        elif cmd in ('gsSP1Triangle', 'gsSP2Triangles'):
            for t in [args[0:3]] + ([args[4:7]] if cmd == 'gsSP2Triangles' else []):
                out.append(dict(v=[state['slots'][int(i)] for i in t], tex=state['tex'] if state['texon'] else None,
                                tile=state['tile'], light=state['light']))
    return out


def read_png(path):
    """8-bit RGBA, RGB, gray + alpha or gray PNG: (w, h, rows of (r, g, b, a))"""
    d = open(path, 'rb').read()
    i, idat = 8, b''
    while i < len(d):
        n, = struct.unpack('>I', d[i:i + 4])
        kind, chunk = d[i + 4:i + 8], d[i + 8:i + 8 + n]
        i += 12 + n
        if kind == b'IHDR':
            w, h, depth, ctype, _, _, interlace = struct.unpack('>IIBBBBB', chunk)
            assert depth == 8 and interlace == 0
        elif kind == b'IDAT':
            idat += chunk
    bpp = {6: 4, 2: 3, 4: 2, 0: 1}[ctype]
    raw = zlib.decompress(idat)
    rows, prev, p = [], bytearray(w * bpp), 0
    for _ in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + w * bpp])
        p += 1 + w * bpp
        for x in range(len(line)):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else (b if pb <= pc else c))) & 255
        prev = line
        px = [tuple(line[x * bpp:(x + 1) * bpp]) for x in range(w)]
        rows.append([q if ctype == 6 else q + (255,) if ctype == 2 else (q[0], q[0], q[0], q[1]) if ctype == 4
                     else (q[0], q[0], q[0], 255) for q in px])
    return w, h, rows


# ---- One-color triangles ----
# Colors this close are one: the skin's yellows, the eyes' whites
SNAP = ((230, 172, 0), (255, 255, 255))


def snap(rgb):
    for c in SNAP:
        if max(abs(rgb[k] - c[k]) for k in range(3)) <= 12:
            return c
    return tuple(rgb[:3])


class Texture:
    def __init__(self, png):
        self.w, self.h, self.px = read_png(png)

    def texel(self, s, t):  # clamped
        return self.px[min(max(int(math.floor(t)), 0), self.h - 1)][min(max(int(math.floor(s)), 0), self.w - 1)]

    def colors(self, uv):
        """The colors (snapped) a triangle shows of the texture: samples under half a texel apart"""
        ext = max(max(c[k] for c in uv) - min(c[k] for c in uv) for k in (0, 1))
        steps = max(8, int(math.ceil(ext * 2)))
        cols = set()
        for a in range(steps + 1):
            for b in range(steps + 1 - a):
                c = steps - a - b
                cols.add(snap(self.texel((uv[0][0] * a + uv[1][0] * b + uv[2][0] * c) / steps,
                                         (uv[0][1] * a + uv[1][1] * b + uv[2][1] * c) / steps)))
        return cols


def color_lights(light, rgb):
    """Lights1 values (ambient, diffuse, direction) times a color"""
    return tuple(light[k] * rgb[k % 3] // 255 for k in range(6)) + light[6:]


# ---- Output ----
def batches(tris):
    """Triangles (vertex keys) in loads of at most 16 vertices: [(keys, triangles)]"""
    left, out = list(tris), []
    while left:
        ids, cur = [], []
        while left:
            best = min(range(len(left)), key=lambda i: sum(1 for x in left[i] if x not in ids))
            new = [x for x in left[best] if x not in ids]
            if len(ids) + len(new) > 16:
                break
            ids += new
            cur.append(left.pop(best))
        out.append((ids, cur))
    return out


class Emitter:
    def __init__(self, prefix):
        self.prefix, self.lines, self.nvtx, self.lights, self.loads = prefix, [], 0, {}, 0

    def light(self, values):
        if values not in self.lights:
            name = '%s_lights_%d' % (self.prefix, len(self.lights))
            self.lights[values] = name
            self.lines.append('static const Lights1 %s = gdSPDefLights1(\n    0x%02x, 0x%02x, 0x%02x,\n'
                              '    0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x\n);\n' % ((name,) + values))
        return self.lights[values]

    def group(self, tris):
        """Vertex arrays for triangles of vertex keys (x, y, z, s, t, r, g, b, a); the DL lines that draw them"""
        dl = []
        for ids, ts in batches(tris):
            name = '%s_vertex_%d' % (self.prefix, self.nvtx)
            self.nvtx += 1
            self.loads += len(ids)
            rows = ['    {{{%6d, %6d, %6d}, 0, {%6d, %6d}, {0x%02x, 0x%02x, 0x%02x, 0x%02x}}},' % k for k in ids]
            self.lines.append('static const Vtx %s[] = {\n%s\n};\n' % (name, '\n'.join(rows)))
            dl.append('gsSPVertex(%s, %d, 0),' % (name, len(ids)))
            loc = [[ids.index(x) for x in t] for t in ts]
            for k in range(0, len(loc) - 1, 2):
                dl.append('gsSP2Triangles(%2d, %2d, %2d, 0x0, %2d, %2d, %2d, 0x0),' % tuple(loc[k] + loc[k + 1]))
            if len(loc) % 2:
                dl.append('gsSP1Triangle(%2d, %2d, %2d, 0x0),' % tuple(loc[-1]))
        return dl

    def dl(self, name, body, static=False):
        self.lines.append('%sconst Gfx %s[] = {\n%s\n};\n' % ('static ' if static else '', name, '\n'.join('    ' + x for x in body)))


def load_block(w):
    return 'gsDPLoadBlock(G_TX_LOADTILE, 0, 0, %d * 32 - 1, CALC_DXT(%d, G_IM_SIZ_16b_BYTES)),' % (w, w)


def lights_cmds(name):
    return ['gsSPLight(&%s.l, 1),' % name, 'gsSPLight(&%s.a, 2),' % name]


def shade_lists(em, shade, white_name, white):
    """After the textured triangles: texture off, the one-color triangles by lights, and the
    original's lights (white_name, values white) left set, as the original leaves them"""
    body = ['gsSPTexture(0xFFFF, 0xFFFF, 0, G_TX_RENDERTILE, G_OFF),', 'gsDPPipeSync(),',
            'gsDPSetCombineMode(G_CC_SHADE, G_CC_SHADE),']
    for light in sorted(shade, key=lambda l: l == white):
        body += lights_cmds(white_name if light == white else em.light(light)) + em.group(shade[light])
    if white not in shade:
        body += lights_cmds(white_name)
    return body + ['gsSPEndDisplayList(),']


# ---- Koopa ----
KOOPA_TEX = {
    'koopa_seg6_texture_06004648': 'koopa_eyes_open', 'koopa_seg6_texture_06004E48': 'koopa_eyes_closed',
    'koopa_seg6_texture_06005648': 'koopa_eye_border', 'koopa_seg6_texture_06005E48': 'koopa_nostrils',
}
EYES = 'koopa_seg6_texture_06004648'
NOSTRILS = 'koopa_seg6_texture_06005E48'
WHITE = 'koopa_seg6_lights_06006E48'


def koopa(em):
    vtx, lights, dls = parse(os.path.join(ROOT, 'actors/koopa/model.inc.c'))
    tex = {s: Texture(os.path.join(ROOT, 'actors/koopa/%s.rgba16.png' % f)) for s, f in KOOPA_TEX.items()}
    # 06007AF8 (eyes open) and 06007B20 (closed) differ only in the eyes' texture, whose
    # one-color triangles are white in both
    tris = walk(dls, vtx, 'koopa_seg6_dl_06007AF8')
    textured = {s: [] for s in (EYES, 'koopa_seg6_texture_06005648', NOSTRILS)}
    shade = {}
    for t in tris:
        light = lights[t['light']]
        uv = [(v['tc'][0] / 32.0, v['tc'][1] / 32.0) for v in t['v']]
        if t['tex'] is not None:
            cols = tex[t['tex']].colors(uv)
            if t['tex'] == EYES:
                cols |= tex['koopa_seg6_texture_06004E48'].colors(uv)
            if len(cols) > 1:
                textured[t['tex']].append(tuple(v['pos'] + v['tc'] + v['c'] for v in t['v']))
                continue
            light = color_lights(light, cols.pop())
        # Untextured: no texture coordinates, so vertices that differed only there are one
        shade.setdefault(light, []).append(tuple(v['pos'] + (0, 0) + v['c'] for v in t['v']))
    body = lights_cmds(WHITE)
    for sym, ts in textured.items():
        if sym == NOSTRILS:
            body += ['gsDPTileSync(),',
                     'gsDPSetTile(G_IM_FMT_RGBA, G_IM_SIZ_16b, 16, 0, G_TX_RENDERTILE, 0, G_TX_CLAMP, 5, G_TX_NOLOD, G_TX_CLAMP, 6, G_TX_NOLOD),',
                     'gsDPSetTileSize(0, 0, 0, (64 - 1) << G_TEXTURE_IMAGE_FRAC, (32 - 1) << G_TEXTURE_IMAGE_FRAC),']
        if sym != EYES:  # the eyes' is loaded by the two lists below
            body += ['gsDPSetTextureImage(G_IM_FMT_RGBA, G_IM_SIZ_16b, 1, %s),' % sym, 'gsDPLoadSync(),',
                     load_block(64 if sym == NOSTRILS else 32)]
        body += em.group(ts)
    em.dl('sat_koopa_head', body + shade_lists(em, shade, WHITE, lights[WHITE]), static=True)
    for orig, eyes in (('06007AF8', EYES), ('06007B20', 'koopa_seg6_texture_06004E48')):
        em.dl('sat_koopa_dl_' + orig, ['gsSPDisplayList(koopa_seg6_dl_06007A60),',
                                       'gsDPSetTextureImage(G_IM_FMT_RGBA, G_IM_SIZ_16b, 1, %s),' % eyes,
                                       'gsDPLoadSync(),', load_block(32), 'gsSPBranchList(sat_koopa_head),'])
    ntex = sum(len(ts) for ts in textured.values())
    return ('Koopa\'s head: %d triangles, %d textured (was %d), %d vertex loads (was 126)'
            % (len(tris), ntex, sum(1 for t in tris if t['tex']), em.loads),
            [('koopa_seg6_dl_' + o, 'sat_koopa_dl_' + o) for o in ('06007AF8', '06007B20')],
            ['koopa_with_shell_geo', 'koopa_without_shell_geo'])


# ---- Goomba ----
GOOMBA_FACE = 'goomba_seg8_texture_08019D30'
GOOMBA_BLINK = 'goomba_seg8_texture_0801A530'
GOOMBA_WHITE = 'goomba_seg8_lights_0801AD30'


def goomba(em):
    vtx, lights, dls = parse(os.path.join(ROOT, 'actors/goomba/model.inc.c'))
    face = Texture(os.path.join(ROOT, 'actors/goomba/goomba_face.rgba16.png'))
    blink = Texture(os.path.join(ROOT, 'actors/goomba/goomba_face_blink.rgba16.png'))
    # 0801B5C8 (eyes open) and 0801B5F0 (blinking) differ only in the face's texture
    tris = walk(dls, vtx, 'goomba_seg8_dl_0801B5C8')
    textured, shade = [], {}
    for t in tris:
        light = lights[t['light']]
        uv = [(v['tc'][0] / 32.0, v['tc'][1] / 32.0) for v in t['v']]
        cols = face.colors(uv) | blink.colors(uv)
        if len(cols) > 1:
            textured.append(tuple(v['pos'] + v['tc'] + v['c'] for v in t['v']))
            continue
        shade.setdefault(color_lights(light, cols.pop()), []).append(tuple(v['pos'] + (0, 0) + v['c'] for v in t['v']))
    body = lights_cmds(GOOMBA_WHITE) + em.group(textured)  # the texture is loaded by the two lists below
    em.dl('sat_goomba_head', body + shade_lists(em, shade, GOOMBA_WHITE, lights[GOOMBA_WHITE]), static=True)
    for orig, sym in (('0801B5C8', GOOMBA_FACE), ('0801B5F0', GOOMBA_BLINK)):
        em.dl('sat_goomba_dl_' + orig, ['gsSPDisplayList(goomba_seg8_dl_0801B560),',
                                        'gsDPSetTextureImage(G_IM_FMT_RGBA, G_IM_SIZ_16b, 1, %s),' % sym,
                                        'gsDPLoadSync(),', load_block(32), 'gsSPBranchList(sat_goomba_head),'])
    return ('Goomba\'s head: %d triangles, %d textured (was %d), %d vertex loads (was 90)'
            % (len(tris), len(textured), len(tris), em.loads),
            [('goomba_seg8_dl_' + o, 'sat_goomba_dl_' + o) for o in ('0801B5C8', '0801B5F0')],
            ['goomba_geo'])


GROUPS = (('group14', 'sat_koopa', koopa), ('common0', 'sat_goomba', goomba))


def main():
    for group, prefix, model in GROUPS:
        em = Emitter(prefix)
        summary, pairs, geos = model(em)
        out = os.path.join(ROOT, 'build/us/actors/%s.c' % group)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out + '.tmp', 'w') as f:
            f.write('// Generated by saturn/lowpoly.py. %s\n' % summary)
            f.write('#include "../../../actors/%s.c"\n\n' % group)
            f.write('\n'.join(em.lines))
            f.write('\n// The display lists the ones above replace (_lowpoly_patch() in sat_main.c)\n')
            f.write('const void *const sat_lowpoly_%s[] = {\n' % group)
            for o, n in pairs:
                f.write('    %s, %s,\n' % (o, n))
            f.write('    0,\n};\n')
            f.write('\n// The geo layouts that use them\nextern const GeoLayout %s;\n' % ', '.join(g + '[]' for g in geos))
            f.write('const GeoLayout *const sat_lowpoly_%s_geos[] = { %s, 0 };\n' % (group, ', '.join(geos)))
        os.replace(out + '.tmp', out)
        print(summary)


if __name__ == '__main__':
    main()
