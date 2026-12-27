# displayxr-depth-check

The checker for [`docs/guides/depth-and-convergence.md`](../../../../docs/guides/depth-and-convergence.md).
Give it a depth map, a stereo pair or a mesh, and a screen. It reports **what lands on the glass**
and **how much depth there is around it**, in millimetres of disparity and in diopters, and compares
that with the comfort zone.

It does not hold a second copy of the rules. For pictures it compiles the runtime's own code
(`u_lift_autoconv`, `u_stereo_auto`, `u_stereo_comfort`, `u_conv_viewsyn`, `conv_policy`) and
reports what that code decides. The object rule (guide §2) has no runtime implementation, so
`dc_mesh.c` is its reference.

It warns and never fails a build by itself: the guide gives defaults, not limits. `--strict` turns
a warning into exit code 2 for a project that wants a gate.

## Build

```bash
./scripts/build_depth_check.sh          # a few seconds, no CMake; writes build-depth-check/
```

The runtime's CMake build also has the target `displayxr-depth-check`, and the test
`depth_check_vectors`.

## Use

```bash
# A depth map from a 2D-to-3D model. --kind is required: a wrong kind gives a wrong answer.
displayxr-depth-check depth room.npy --kind metric
displayxr-depth-check depth frame.png --kind inverse --amount thickness:0.08

# A stereo pair.
displayxr-depth-check stereo left.jpg right.jpg
displayxr-depth-check stereo --sbs photo_2x1.jpg

# A model, also turned through 360 degrees.
displayxr-depth-check mesh watch.glb --turn 24
displayxr-depth-check mesh shape:sphere shape:box:1,1,3

# Another screen, another viewer, machine-readable.
displayxr-depth-check depth room.npy --kind metric --width-mm 597 --distance-m 0.8 --json
```

| Input | Formats |
|---|---|
| Depth map | `.pfm`, `.npy` (2-D float32 or float64), or an 8 / 16-bit image (scaled to 0..1) |
| Stereo pair | two pictures of the same size, or one side-by-side picture with `--sbs` |
| Mesh | `.glb` (static triangles, float positions, no compression) or `.obj`; y up, +z toward the viewer |

`--kind` for a depth map: `metric` (metres), `metric-inverse` (1/m), `inverse` or `disparity`
(larger = nearer, unknown scale and shift), `depth` (larger = farther).

## What the report says

Sign and units are the same everywhere: `front` is toward the viewer, `behind` is into the screen,
disparity is on the glass.

**Depth map**

- `rule`: the picture rule's answer. `glass_h` is the nearness placed on the glass, normalised over
  the frame (0 = farthest, 1 = nearest); `percentile_h` and `cluster_h` are its two halves.
  `valid=no` means the rule holds the previous value.
- `glass`: where the plane lands after the amount model. `h_minus_rule` is the difference from the
  rule; it is not zero when the path between the rule and the pixels uses another range.
- `amount`: disparity in front and behind (1st and 99th percentile of the picture; `_max` are the
  extremes), the same in diopters and as a distance from the glass, and `share_front`, the part
  of the picture in front.
- `ceiling_k` (in every amount): the factor a converter would scale the depth by, about the glass,
  to fit the comfort zone. It judges the 5th and 95th percentile of the content, is 1 when nothing
  exceeds, and is never above 1: the zone is a ceiling, not an amount to stretch to.

`--amount` selects how nearness becomes depth:

| Value | Model |
|---|---|
| `runtime` (default) | the runtime's own route: `conv_policy` range, convergence and budget, then the reference view synthesis |
| `budget:<f>` | the same route with a fixed total disparity, as a fraction of the width |
| `thickness:<m>` | a relief of this physical thickness around the rule's plane (relative depth) |
| `relief:<a>,<b>` | `z in front of the glass = a / depth + b`, metres: the `relief_scale` / `relief_offset` a provider reports |
| `none` | placement only |

**Stereo pair**

- `rule`: the disparity the rule puts on the glass, and the nearest and farthest content, in
  percent of the picture width (positive = behind).
- `as_authored`: the pair shown as it is. `with_rule`: after the rule has moved the plane.

**Mesh**: one result per rule.

| Rule | Glass |
|---|---|
| `third-of-range` | guide §2: one third of the 5-95 % depth range in front, read at every angle |
| `area-percentile-live` | the shortcut (75th area percentile), read at every angle |
| `area-percentile-at-load` | the shortcut read once, and kept as the object turns about its pivot |
| `third-of-range-sampled` | the §2 rule from the first 2048 samples in draw order, as a renderer computes it each frame; the shares are judged against all 65536 |

- `range_share_front`: the share of the 5-95 % depth range in front of the glass (the rule's own
  measure: 0.333 by construction for the first rule).
- `area_share_front`: the share of the surface in front (0.25 by construction for the second).
- `turn`: the spread of both over the sweep, and the worst disparity with its angle.

The surface is sampled by area with the same generator and seed as the model viewer's and the web
SDK's framing, and the model is scaled to the tile with the web SDK's fit, so the millimetres are
those of a model shown at its default size. `--mm-per-unit` replaces the fit.

**Warnings**

| Code | Meaning |
|---|---|
| `front-exceeds-zone`, `behind-exceeds-zone` | more disparity than the comfort zone at this distance |
| `diverges` | something lies beyond infinity for the viewer's eyes |
| `flat` | the total is under 5 % of the zone: it will read as a flat picture |
| `front-heavy` | more in front than behind |
| `nothing-in-front` | under 2 % of the content is in front of the glass |

A metric depth map is never called `flat`. A metric model keeps real proportions, so a distant
scene has less depth than a near one, by design; the report then carries
`info=low-depth-distant-scene` and no warning.

A capture or a number proves placement and amount. Comfort and ghosting need a person at a panel.

## Test vectors for ports

`tests/vectors/depth_vectors.json` holds small inputs with the reference's answers: depth grids for
the picture rule, shapes for the object rule, the comfort zone at three distances, and the
disparity of a point. A port in another language or repository reads the file, runs its own code
and compares within the file's `tolerance`.

```bash
displayxr-depth-check vectors > tests/vectors/depth_vectors.json   # regenerate
displayxr-depth-check vectors --check tests/vectors/depth_vectors.json
```

The `depth_check_vectors` test runs the second line. It fails when the reference code no longer
gives the committed answers. Then regenerate the file in the same change, and tell the projects
listed at the end of the guide.

`sampled_object_rule` pins the rule as renderers compute it (first 2048 samples in draw order) on
one small mesh the file describes. displayxr-common and the web SDK pin the same mesh and values,
so passing it means the port draws the same points in the same order.

`comfort_ceiling` holds the zone as distances from the glass in metres and that factor, for a
converter that reduces its depth to fit the zone (runtime issue #3136).

A shape in `object_rule` is `sphere` (diameter 1), `cube` (side 1), `slab` (1 x 1 x 0.02, its
face toward the viewer), `ellipsoid:<rx>,<ry>,<rz>` (radii) or `box:<x>,<y>,<z>` (sizes); `yaw_deg`
turns it about the vertical axis.
