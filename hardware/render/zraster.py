"""Scanline z-buffer rasteriser, pure Python.

render_mesh.py sorted whole triangles back-to-front, which is only ever an
approximation: a large flat face has no single depth, so the lid's top surface
kept losing to the walls of the vent slots cut through it, and the slots came
out as broken outlines. Depth has to be resolved per pixel, not per triangle.

The projection is orthographic, so depth interpolates exactly linearly in
screen space -- no perspective divide, no correction term. That makes the inner
loop cheap enough to run in plain Python: two array() buffers, one compare and
two stores per covered pixel.
"""
import math, struct, zipfile, sys, pathlib
from array import array
import xml.etree.ElementTree as ET
from PIL import Image

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from render_mesh import load, _norm, KEY, FILL, VIEW


def render(tris, out_path, size=1100, ss=2, yaw=-38, pitch=26,
           base=(201, 204, 209), ambient=0.34, key=0.62, fill=0.26,
           spec=0.30, shine=26):
    W = H = size * ss
    cy, sy = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
    cp, sp = math.cos(math.radians(pitch)), math.sin(math.radians(pitch))

    def rot(p):
        x, y, z = p
        x, y = x*cy - y*sy, x*sy + y*cy
        y, z = y*cp - z*sp, y*sp + z*cp
        return x, y, z

    rt = [(rot(a), rot(b), rot(c)) for a, b, c in tris]
    xs = [p[0] for t in rt for p in t]
    zs = [p[2] for t in rt for p in t]
    minx, maxx, minz, maxz = min(xs), max(xs), min(zs), max(zs)
    span = max(maxx - minx, maxz - minz) or 1.0
    scale = (W * 0.90) / span
    ox = W/2 - (minx + maxx)/2 * scale
    oz = H/2 + (minz + maxz)/2 * scale

    kx, ky, kz = _norm(KEY)
    fx, fy, fz = _norm(FILL)
    hx, hy, hz = _norm((kx + VIEW[0], ky + VIEW[1], kz + VIEW[2]))

    INF = 1e30
    zbuf = array("f", [INF]) * (W * H)
    cbuf = array("I", [0]) * (W * H)

    for (ax, ay, az), (bx, by, bz), (cx, cy_, cz) in rt:
        ux, uy, uz = bx-ax, by-ay, bz-az
        vx, vy, vz = cx-ax, cy_-ay, cz-az
        nx, ny, nz = uy*vz - uz*vy, uz*vx - ux*vz, ux*vy - uy*vx
        nl = math.sqrt(nx*nx + ny*ny + nz*nz)
        if nl == 0:
            continue
        nx, ny, nz = nx/nl, ny/nl, nz/nl
        if ny > 0:
            nx, ny, nz = -nx, -ny, -nz
        sh = (ambient + key*max(0.0, nx*kx + ny*ky + nz*kz)
                      + fill*max(0.0, nx*fx + ny*fy + nz*fz))
        hl = spec * max(0.0, nx*hx + ny*hy + nz*hz) ** shine
        r, g, b = (min(255, int(c*sh + 255*hl)) for c in base)
        col = 0xFF000000 | (b << 16) | (g << 8) | r      # RGBA little-endian

        # screen space: x right, y down, depth = rotated y (smaller is nearer)
        P = ((ax*scale + ox, oz - az*scale, ay),
             (bx*scale + ox, oz - bz*scale, by),
             (cx*scale + ox, oz - cz*scale, cy_))
        e = ((P[0], P[1]), (P[1], P[2]), (P[2], P[0]))

        y0 = max(0, int(math.floor(min(p[1] for p in P))))
        y1 = min(H - 1, int(math.ceil(max(p[1] for p in P))))
        for y in range(y0, y1 + 1):
            yc = y + 0.5
            hits = []
            for (pax, pay, paz), (pbx, pby, pbz) in e:
                if (pay <= yc < pby) or (pby <= yc < pay):
                    t = (yc - pay) / (pby - pay)
                    hits.append((pax + t*(pbx-pax), paz + t*(pbz-paz)))
            if len(hits) < 2:
                continue
            hits.sort()
            xl, zl = hits[0]
            xr, zr = hits[-1]
            if xr - xl < 1e-9:
                continue
            dz = (zr - zl) / (xr - xl)
            xa = max(0, int(math.ceil(xl - 0.5)))
            xb = min(W - 1, int(math.floor(xr - 0.5)))
            if xb < xa:
                continue
            z = zl + (xa + 0.5 - xl) * dz
            row = y * W
            for x in range(xa, xb + 1):
                i = row + x
                if z < zbuf[i]:
                    zbuf[i] = z
                    cbuf[i] = col
                z += dz

    img = Image.frombuffer("RGBA", (W, H), cbuf.tobytes(), "raw", "RGBA", 0, 1)
    bb = img.getbbox()
    if bb:
        pad = 10 * ss
        bb = (max(0, bb[0]-pad), max(0, bb[1]-pad), min(W, bb[2]+pad), min(H, bb[3]+pad))
        img = img.crop(bb)
    img = img.resize((max(1, img.width//ss), max(1, img.height//ss)), Image.LANCZOS)
    img.save(out_path, optimize=True)
    return img.size


if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    kw = {}
    for a in sys.argv[3:]:
        k, v = a.split("=")
        kw[k] = float(v) if k in ("yaw", "pitch", "ambient", "key", "fill", "spec") else int(v)
    sz = render(load(src), dst, **kw)
    print(f"  {dst.rsplit('/',1)[-1]:38s} {sz[0]}x{sz[1]}")
