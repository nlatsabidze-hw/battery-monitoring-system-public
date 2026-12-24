# Enclosures

Two printed enclosures: a sealed case for the sensor nodes, and a desk stand for the display. Both were designed parametrically in Fusion, generated from scripts rather than drawn by hand, so a dimension change regenerates the body instead of being patched into a sketch.

## Sensor node case

![Sensor node case, open](sensor-node-case.png)

| File | What it is |
|---|---|
| `sensor-node-case.3mf` | the model — base and lid |
| `sensor-node-case-print-plate.stl` | both parts arranged on the plate, ready to slice |

A two-part box. The base carries corner bosses that the board stack screws down to, and a single cable port in the side wall — one entry for the battery tap and the current clamp's lead, so there is only one place to seal.

The lid seats on a perimeter rib that locates it against the base, and is held by four M3 screws into counterbored corners so nothing stands proud of the top face. Every edge is filleted: partly for looks, mostly because a sharp printed corner is the first thing to chip when something knocks it.

**The vent grid is not decoration.** The XL7015 buck is dropping 36 V to 5 V continuously, inside a closed box, in a warehouse with no air conditioning. The heat has to leave.

Printed, populated, and installed:

| | |
|---|---|
| ![Case open with the board inside](../docs/node-case-open.jpg) | ![Case closed](../docs/node-case-closed.jpg) |
| The board stack screwed into the base | Closed, with the vent grid |
| ![Installed on a battery](../docs/node-installed-open.jpg) | ![The battery with node and clamp](../docs/battery-with-node-and-clamp.jpg) |
| On the pack, lid off | The finished install: node, clamp and tap |

This case went through a lot of versions before this one — standard M3 mounts, side mounts, ribbed sides for stiffness, a seamless variant, a compact 50 × 70 without bosses, and an asymmetric 54 × 70 with different wall clearances left and right to clear the board stack. Being able to regenerate rather than redraw is what made that practical.

## Desk display

| File | What it is |
|---|---|
| `desk-display-base.3mf` | the wedge stand |
| `desk-display-front-panel.3mf` | the bezel |

![Desk display base](desk-display-base.png)

The base is a wedge, not a box. The display sits on a desk and is read at a glance from across a room, so the screen is tilted toward the viewer rather than lying flat. The back wall carries the USB-C cutout, four bosses take the front panel, and the board drops into a recessed seat.

![Desk display front panel](desk-display-front-panel.png)

The front panel is a bezel with the screen aperture, four M3 fixings into counterbored seats, and an inner step that the board registers against. The bezel is what turns an exposed PCB into something you would put on a desk on purpose.

| | |
|---|---|
| ![The printed bezel](../docs/desk-display-panel-printed.jpg) | ![The assembled display](../docs/desk-display-assembled.jpg) |
| The bezel, printed | Assembled — the wedge is the point |

## Printing

Both parts print without supports in the orientation they are saved in. The sensor case plate is arranged so the lid's visible top face is against the build plate.

![The sensor case print plate](sensor-node-case-print-plate.png)

*`sensor-node-case-print-plate.stl` — both parts as they are laid out for printing.*

All renders on this page are drawn directly from the mesh in the files beside them, so what you see is the geometry you would download.
