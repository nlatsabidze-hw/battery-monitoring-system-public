# Enclosures

Three printed parts: a case for the sensor nodes, which went through two generations, and a stand and bezel for the desk display. All of them were designed parametrically in Fusion, generated from scripts rather than drawn by hand, so a dimension change regenerates the body instead of being patched into a sketch. That is what made the iteration below cheap enough to bother with.

Every render on this page is drawn straight from the mesh in the file beside it, by a small [z-buffer rasteriser](render/), so what you see is the geometry you would download — not a picture of an earlier export.

---

## Sensor node case

### Generation 1 — screws inside the box

| File | What it is |
|---|---|
| `sensor-node-case-v1.3mf` | base and lid |
| `sensor-node-case-v1-print-plate.stl` | both parts arranged on the plate, ready to slice |

<img src="sensor-node-case-v1.png" width="560">

A two-part box, 76 × 92 × 28.5 mm. The base carries corner bosses that the board stack screws down to, plus a single cable port in the side wall — one entry for the battery tap and the clamp's lead, so there is only one place to seal. The lid seats on a perimeter rib and is held by four M3 screws into counterbored corners, so nothing stands proud of the top face.

**The vent grid is not decoration.** The XL7015 buck drops 36 V to 5 V continuously, inside a closed box, in a warehouse with no air conditioning. The heat has to leave.

| | |
|---|---|
| <img src="../docs/node-case-open.jpg" width="290"> | <img src="../docs/node-case-closed.jpg" width="290"> |
| Printed, with the board stack in the base | Closed, with the vent grid |

### Generation 2 — ears outside the box

| File | What it is |
|---|---|
| `sensor-node-case-v2-base.3mf` | base, 75 × 91 × 28.5 mm |
| `sensor-node-case-v2-lid.3mf` | lid, 77 × 93 × 10 mm |

| | |
|---|---|
| <img src="sensor-node-case-v2-base.png" width="380"> | <img src="sensor-node-case-v2-lid.png" width="380"> |
| Base, with the four ears | Lid, grown 2 mm to cover them |

**This is the one on the trucks.** Generation 1 was a good box and a bad fitting. Its screws go down through the lid into the base, which fastens the case to itself and to nothing else — fine on a bench, useless on a battery, where the thing has to stay put under a vehicle that runs all day.

Generation 2 moves the fixings out to four external ears with brass heat-set inserts, so the case bolts to the battery tray and threads into metal rather than into plastic that creeps. The lid's footprint grew 2 mm in each direction to cover them. The box itself barely changed — only how it holds on did.

| | |
|---|---|
| <img src="../docs/node-v1-cable-tied.jpg" width="290"> | <img src="../docs/node-installed-open.jpg" width="290"> |
| **Before** — generation 1 on a pack, held by a cable tie across the lid. It covers the vents it crosses, it has to come off to open the box, and it is weaker than the case it holds. | **After** — generation 2 bolted down through its ears. Inside: the ESP32, the ADS1115 and the buck, on hand-wired protoboard. |

---

## Desk display

| File | What it is |
|---|---|
| `desk-display-base.3mf` | the wedge stand |
| `desk-display-front-panel.3mf` | the bezel |

| | |
|---|---|
| <img src="desk-display-assembled-cad.png" width="380"> | <img src="desk-display-exploded-cad.png" width="380"> |
| How it goes together | base ← board ← bezel |

The bezel is shown in red only to separate it from the stand; both parts print in whatever you load.

The base is a wedge, not a box. The display is read at a glance from across a room, so the screen tilts toward the viewer instead of lying flat. The back wall carries the USB-C cutout, four bosses take the front panel, and the board drops into a recessed seat. The bezel adds the screen aperture, four M3 fixings into counterbored seats, and an inner step the board registers against. Both parts were dimensioned from measurements taken off the actual board rather than from a datasheet drawing.

| | |
|---|---|
| <img src="../docs/desk-display-panel-printed.jpg" width="290"> | <img src="../docs/desk-display-assembled.jpg" width="380"> |
| The bezel, printed | Printed and assembled — compare with the CAD above |

---

## Printing

Every part prints without supports in the orientation it is saved in. The generation 1 plate is arranged so the lid's visible top face lies against the build plate. Generation 2's ears need brass M3 heat-set inserts, pressed in with a soldering iron after printing.

## About the renders

The images here are produced by a short pure-Python rasteriser, in [`render/`](render/) — no numpy on the machine that made them, and no slicer screenshot either. It reads the triangles out of the 3MF or STL, shades each face with a three-point light rig and a Blinn-Phong highlight, and resolves visibility with a per-pixel z-buffer.

The z-buffer matters more than it sounds. An earlier version sorted whole triangles back-to-front, and the lid's large top face kept losing to the walls of the vent slots cut through it, so the slots came out as broken outlines. Depth has to be decided per pixel. Because the projection is orthographic, depth interpolates exactly linearly across a scanline, which keeps the inner loop cheap enough to run in plain Python.
