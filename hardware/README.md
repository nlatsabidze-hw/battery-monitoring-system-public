# Enclosures

Three printed parts: a case for the sensor nodes, which went through two generations, and a stand and bezel for the desk display. All of them were designed parametrically in Fusion, generated from scripts rather than drawn by hand, so a dimension change regenerates the body instead of being patched into a sketch. That is what made the iteration below cheap enough to bother with.

Every render on this page is drawn straight from the mesh in the file beside it, by a small [z-buffer rasteriser](#about-the-renders), so what you see is the geometry you would download — not a picture of an earlier export.

---

## Sensor node case

### Generation 1 — screws inside the box

| File | What it is |
|---|---|
| `sensor-node-case-v1.3mf` | base and lid |
| `sensor-node-case-v1-print-plate.stl` | both parts arranged on the plate, ready to slice |

![Generation 1, open](sensor-node-case-v1.png)

A two-part box, 76 × 92 × 28.5 mm. The base carries corner bosses that the board stack screws down to, plus a single cable port in the side wall — one entry for the battery tap and the clamp's lead, so there is only one place to seal. The lid seats on a perimeter rib and is held by four M3 screws into counterbored corners, so nothing stands proud of the top face.

**The vent grid is not decoration.** The XL7015 buck drops 36 V to 5 V continuously, inside a closed box, in a warehouse with no air conditioning. The heat has to leave.

| | |
|---|---|
| ![Open, with the board inside](../docs/node-case-open.jpg) | ![Closed](../docs/node-case-closed.jpg) |
| Printed, with the board stack in the base | Closed, with the vent grid |

### Generation 2 — ears outside the box

| File | What it is |
|---|---|
| `sensor-node-case-v2-base.3mf` | base, 75 × 91 × 28.5 mm |
| `sensor-node-case-v2-lid.3mf` | lid, 77 × 93 × 10 mm |

| | |
|---|---|
| ![Generation 2 base](sensor-node-case-v2-base.png) | ![Generation 2 lid](sensor-node-case-v2-lid.png) |

**This is the one on the trucks.** Generation 1 was a good box and a bad fitting. Its screws go down through the lid into the base, which fastens the case to itself and to nothing else — fine on a bench, useless on a battery, where the thing has to stay put under a vehicle that runs all day.

![Generation 1 held on with a cable tie](../docs/node-v1-cable-tied.jpg)

*Generation 1 on a pack. A cable tie across the lid was the only attachment the design allowed: it covers the vents it crosses, it has to come off to open the box, and it is weaker than the case it holds.*

Generation 2 moves the fixings out to four external ears with brass heat-set inserts, so the case bolts to the battery tray and the lid still comes off without disturbing the mounting. The lid's footprint grew 2 mm in each direction to cover them. The box itself barely changed — only how it holds on did.

![Generation 2 installed on a pack](../docs/node-installed-open.jpg)

*Installed, lid off. The four ears and their brass inserts are visible at the corners; inside are the ESP32, the ADS1115 and the buck, on hand-wired protoboard.*

---

## Desk display

| File | What it is |
|---|---|
| `desk-display-base.3mf` | the wedge stand |
| `desk-display-front-panel.3mf` | the bezel |

| | |
|---|---|
| ![The display assembled in CAD](desk-display-assembled-cad.png) | ![Exploded view](desk-display-exploded-cad.png) |
| How it goes together | base ← board ← bezel |

The bezel is shown in red only to separate it from the stand; both parts print in whatever you load.

![Desk display base](desk-display-base.png)

The base is a wedge, not a box. The display is read at a glance from across a room, so the screen tilts toward the viewer instead of lying flat. The back wall carries the USB-C cutout, four bosses take the front panel, and the board drops into a recessed seat.

![Desk display front panel](desk-display-front-panel.png)

The front panel is a bezel with the screen aperture, four M3 fixings into counterbored seats, and an inner step that the board registers against. Both parts were dimensioned from measurements taken off the actual board rather than from a datasheet drawing.

| | |
|---|---|
| ![The printed bezel](../docs/desk-display-panel-printed.jpg) | ![Assembled](../docs/desk-display-assembled.jpg) |
| The bezel, printed | Printed and assembled — compare with the CAD above |

---

## Printing

Every part prints without supports in the orientation it is saved in. The generation 1 plate is arranged so the lid's visible top face lies against the build plate.

![The print plate](sensor-node-case-v1-print-plate.png)

Generation 2's ears need brass M3 heat-set inserts, pressed in with a soldering iron after printing.

## About the renders

The images here are produced by a short pure-Python rasteriser, in [`render/`](render/), — no numpy on the machine that made them, and no slicer screenshot either. It reads the triangles out of the 3MF or STL, shades each face with a three-point light rig and a Blinn-Phong highlight, and resolves visibility with a per-pixel z-buffer.

The z-buffer matters more than it sounds. An earlier version sorted whole triangles back-to-front, and the lid's large top face kept losing to the walls of the vent slots cut through it, so the slots came out as broken outlines. Depth has to be decided per pixel. Because the projection is orthographic, depth interpolates exactly linearly across a scanline, which keeps the inner loop cheap enough to run in plain Python.
