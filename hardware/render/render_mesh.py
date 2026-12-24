"""Software renderer for STL / 3MF meshes — studio look, no dependencies but PIL.

There is no numpy on this machine, so a per-pixel z-buffer in pure Python would
take minutes per part. Instead this fills triangles with PIL (which is C) and
gets its quality from four places:

  * three-point lighting plus a Blinn-Phong highlight, so curvature and fillets
    read as form instead of flat grey;
  * sorting by each triangle's FARTHEST vertex rather than its centroid, which
    is what stops a big wall face from punching through the parts in front of it;
  * outlining every triangle in its own fill colour, which closes the hairline
    seams PIL leaves between adjacent polygons;
  * 3x supersampling, then one Lanczos downsample.

Flat shading is deliberate. These are hard-edged mechanical parts and smoothing
their normals would round off exactly the chamfers worth looking at.

Output is RGBA on a transparent ground. Ambient is kept high enough that the
darkest face stays clear of GitHub's dark page (#0d1117, luma 17).
"""
import math, struct, zipfile, sys
import xml.etree.ElementTree as ET
from PIL import Image, ImageDraw


# ---------- loading ----------

def load_stl(path):
    with open(path, "rb") as f:
        n = struct.unpack("<I", f.read(84)[80:84])[0]
        data = f.read(n * 50)
    out = []
    for i in range(n):
        o = i * 50 + 12                       # skip the stored normal, we recompute
        v = struct.unpack("<9f", data[o:o + 36])
        out.append(((v[0], v[1], v[2]), (v[3], v[4], v[5]), (v[6], v[7], v[8])))
    return out


def _mat(s):
    n = [float(x) for x in s.split()]
    return n if len(n) == 12 else None


def _apply(m, p):
    if not m:
        return p
    x, y, z = p
    return (m[0]*x + m[3]*y + m[6]*z + m[9],
            m[1]*x + m[4]*y + m[7]*z + m[10],
            m[2]*x + m[5]*y + m[8]*z + m[11])


def load_3mf(path):
    with zipfile.ZipFile(path) as z:
        name = next(n for n in z.namelist() if n.endswith("3dmodel.model"))
        root = ET.fromstring(z.read(name))
    nsu = root.tag.split("}")[0].strip("{")
    ns = {"m": nsu}

    objects = {}
    for obj in root.iter("{%s}object" % nsu):
        mesh = obj.find("m:mesh", ns)
        if mesh is None:
            continue
        verts = [(float(v.get("x")), float(v.get("y")), float(v.get("z")))
                 for v in mesh.find("m:vertices", ns)]
        objects[obj.get("id")] = [
            (verts[int(t.get("v1"))], verts[int(t.get("v2"))], verts[int(t.get("v3"))])
            for t in mesh.find("m:triangles", ns)]

    out = []
    build = root.find("m:build", ns)
    if build is not None and len(build):
        for item in build:
            tris = objects.get(item.get("objectid"), [])
            m = _mat(item.get("transform")) if item.get("transform") else None
            out += [tuple(_apply(m, p) for p in t) for t in tris]
    if not out:
        for tris in objects.values():
            out += tris
    return out


def load(path):
    return load_3mf(path) if path.lower().endswith(".3mf") else load_stl(path)


# ---------- rendering ----------

KEY  = (-0.40, -0.62,  0.68)      # main light, over the viewer's left shoulder
FILL = ( 0.62, -0.42,  0.18)      # soft bounce from the right, kills dead shadow
VIEW = ( 0.0,  -1.0,   0.0)       # orthographic camera looks along -Y


def _norm(v):
    l = math.sqrt(sum(c*c for c in v)) or 1.0
    return tuple(c/l for c in v)


def render(tris, out_path, size=1200, ss=3, yaw=-38, pitch=26,
           base=(201, 204, 209), ambient=0.34, key=0.62, fill=0.26,
           spec=0.30, shine=26):
    W = size * ss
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
    scale = (W * 0.88) / span
    ox = W/2 - (minx + maxx)/2 * scale
    oz = W/2 + (minz + maxz)/2 * scale

    kx, ky, kz = _norm(KEY)
    fx, fy, fz = _norm(FILL)
    hx, hy, hz = _norm((kx + VIEW[0], ky + VIEW[1], kz + VIEW[2]))   # Blinn halfway

    faces = []
    for (ax, ay, az), (bx, by, bz), (cx, cy_, cz) in rt:
        ux, uy, uz = bx-ax, by-ay, bz-az
        vx, vy, vz = cx-ax, cy_-ay, cz-az
        nx, ny, nz = uy*vz - uz*vy, uz*vx - ux*vz, ux*vy - uy*vx
        nl = math.sqrt(nx*nx + ny*ny + nz*nz)
        if nl == 0:
            continue
        nx, ny, nz = nx/nl, ny/nl, nz/nl
        if ny > 0:                                  # face the camera either way
            nx, ny, nz = -nx, -ny, -nz

        sh = (ambient
              + key  * max(0.0, nx*kx + ny*ky + nz*kz)
              + fill * max(0.0, nx*fx + ny*fy + nz*fz))
        hl = spec * max(0.0, nx*hx + ny*hy + nz*hz) ** shine
        col = tuple(min(255, int(c*sh + 255*hl)) for c in base)

        faces.append((max(ay, by, cy_),             # farthest vertex: a safer sort key
                      ((ax*scale + ox, oz - az*scale),
                       (bx*scale + ox, oz - bz*scale),
                       (cx*scale + ox, oz - cz*scale)),
                      col + (255,)))

    faces.sort(key=lambda f: -f[0])

    img = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    for _, pts, col in faces:
        d.polygon(pts, fill=col, outline=col)       # outline closes the seams

    bb = img.getbbox()
    if bb:
        pad = 10 * ss
        bb = (max(0, bb[0]-pad), max(0, bb[1]-pad),
              min(W, bb[2]+pad), min(W, bb[3]+pad))
        img = img.crop(bb)
    img = img.resize((max(1, img.width//ss), max(1, img.height//ss)), Image.LANCZOS)
    img.save(out_path, optimize=True)

    px = [q[:3] for q in img.convert("RGBA").getdata() if q[3] > 220]
    lo = min(sum(c)//3 for c in px)
    hi = max(sum(c)//3 for c in px)
    return len(faces), img.size, lo, hi


if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    kw = {}
    for a in sys.argv[3:]:
        k, v = a.split("=")
        kw[k] = float(v) if k in ("yaw", "pitch", "ambient", "key", "fill", "spec") else int(v)
    n, sz, lo, hi = render(load(src), dst, **kw)
    print(f"{dst.rsplit('/',1)[-1]:38s} {n:>6d} tris  {sz[0]}x{sz[1]}  luma {lo}-{hi}")
