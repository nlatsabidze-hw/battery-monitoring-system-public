# Render tool

Draws the enclosure renders on the page above, straight from the `.3mf` and `.stl`
files beside them. Requires only Pillow.

```
python zraster.py ../sensor-node-case-v1.3mf out.png size=1300 ss=3
python zraster.py ../sensor-node-case-v1-print-plate.stl plate.png size=1300 ss=3 pitch=58
```

`size` is the output edge in pixels before cropping, `ss` the supersampling factor,
`yaw` and `pitch` the camera angles in degrees. `render_mesh.py` holds the loaders
and the light rig; `zraster.py` holds the scanline z-buffer and is the one to run.

Written because there is no numpy on the machine that produced these images, and a
slicer screenshot is not a product render.
