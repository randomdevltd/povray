# Scattering field: proof of the model

A pile of small translucent members (bricks, leaves) is treated as one body: a voxel grid over the pile, the
members and their cavities averaged into one medium, and a solve that carries light from member to member.
These scripts test that model against explicit Monte Carlo through the real geometry before any engine work.
Units are mm. Python 3 with numpy and a C++17 compiler with OpenMP; the C++ references build on first use.

```
python3 proof_solids.py results-solids.json      # solver, reach, glow and occluder checks (bricks)
python3 proof_sheets.py results-sheets.json      # leaf slab: ordinates against explicit leaves
python3 proof_render.py out 1 4                  # field for demo-wall.pov4 at reach_scale 1 and 4
```

## Averaging rule (solids)

Random lines through the pile (the field's splat) measure the solid fraction, the interface area per volume
and the first two moments of the air chords between solid faces, and the mean solid chord (twice the wall
thickness for plates). One flat wall of the member's flesh, lit diffusely, gives the wall response: specular
and diffuse reflection, transmission, absorption, the mean cosine between the directions in and out, and the
lateral spread of the light that leaves it. Light in the pile is then a persistent random walk of wall events:

- absorption per unit air path `sigma_a = A / m1`;
- diffusion `D = (m2 + 2 m1^2 a g / (1 - a g) + spread) / (6 m1)`, with `m1`, `m2` the air chord moments,
  `a = 1 - A` the light an event keeps and `g` its mean cosine (specular, diffuse and transmitted exits each
  with their own); `spread` is the wall's lateral spread plus its thickness for transmitted light. This is the
  exact second moment of the killed walk, which the reference measures;
- reach (decay length) `L = sqrt(D / sigma_a)`; `reach_scale s` divides `sigma_a` by `s^2`.

The flesh comes from method 2's own inputs: reduced scattering `1 / translucency`, albedo from inverting the
pigment times diffuse through the classic dipole's total reflectance. The renderer inverts its own boundary
table instead (`SubsurfaceBoundary::Total`); the engine field will use that, and the proof's reference and rule
share one absorption so their comparison does not depend on it.

## Results

Solver (`field_solve.py`): a point source in a uniform medium matches the analytic Green's function within
1.8% from 5 to 30 mm; every solve's energy ledger (source = absorbed + leaked + into occluders) closes to
better than 1e-7 of the source, with and without an opaque occluder.

Reach of the pile, explicit Monte Carlo (diffusion-equivalent reach `sqrt(<r^2>/6)` at absorption, two seeds)
against the rule. Both sides build the same pile (one random stream for the missing bricks):

| flesh | stacking | reference mm (seeds) | rule mm | rule / reference |
|---|---|---|---|---|
| white ABS (pigment 0.81, translucency 0.1) | running bond, gaps | 8.3 (7.9, 8.7) | 10.3 | 1.24 |
| white ABS | running bond, gaps, 12% missing | 10.3 (10.1, 10.5) | 12.5 | 1.21 |
| translucent (0.81, 1.0) | running bond, gaps | 43.3 (43.5, 43.2) | 41.6 | 0.96 |
| translucent | running bond, gaps, 12% missing | 51.6 (52.0, 51.2) | 50.0 | 0.97 |
| clear-ish (0.90, 2.0) | running bond, gaps | 154.1 (153.7, 154.4) | 144.9 | 0.94 |
| clear-ish | running bond, gaps, 12% missing | 181.4 (180.8, 181.9) | 174.6 | 0.96 |
| white / translucent / clear | aligned grid, bricks touching | 37.1 / 57.1 / 159.3 | 10.2 / 40.9 / 150.2 | 0.27 / 0.72 / 0.94 |

Light buried in a cavity, absorbed power per volume against distance, field over explicit pile (the field box
twice the pile's tile across, so its open faces stay far away): translucent flesh within 0.81-1.16 from 14 to
250 mm (6 reach lengths); white ABS within 0.93-1.9 out to about 40 mm (4 reach lengths), then the rule's 24%
longer reach shows as a growing excess in the far, faint tail (3.8 at 62 mm, where the light is down by e^-5).

Limits found:

- The rule is within -6% to +24% on reach for stacked piles; it overestimates thick-walled (white) flesh in
  closed cavities and slightly underestimates clear flesh, where light also travels inside the walls.
- An aligned grid with straight gaps running through the whole pile channels light along the gap planes
  (grazing flights of any length). No averaged medium carries that; the reference's reach is then dominated by
  those flights. Real piles with offset courses do not show it.

Sheets (`proof_sheets.py`, LAI 2-6, sun 30 and 60 degrees, leaves rho/tau 0.45/0.45 and 0.10/0.08; the
explicit leaves fill a slab padded by half a leaf so leaf area per depth is even up to the faces): the direct
beam follows Beer-Lambert `exp(-G LAI / mu)` within -8% to +12% of the explicit leaves (the larger errors at
the deepest, faintest beams); light scattered two or more times, which the field carries, matches the explicit
leaves within -4% to +9% at the top and bottom of the canopy; the ordinates conserve energy to 1e-6 (each cell
takes the beam lost across it, orders run until the light still scattering is below 1e-6). Light scattered once
leaves the top 12-18% low in the ordinates' coarse 26 directions; the field does not carry that order, which
the renderer traces directly.

## The renderer against this proof

`engine_check.py` builds the same running-bond pile as a scene (10 x 12 x 10 hollow bricks, 8 mm voxels, 16 splat
lines per voxel), runs the renderer with the option `Scattering_Field_Dump=<dir>` (the environment variable
`POV_SCATTERING_FIELD_DUMP` when the option is not given) so it writes its voxel grid there, and compares
(`engine_check.py "<povray command>" <dir> white|translucent|clear [solve|couple]`; the command may be the render
queue's `rq run --purpose "..." --rw <dir> --build <name> --`, which sees the directory under the same path):

- the splat: the renderer's lines over the pile's interior voxels against `splat` over the periodic tile;
- the averaged medium of sample voxels against `effective_medium` on their own pooled measurements;
- with `solve`: the same pile with an opaque core and two sources, the renderer's diffusion solve on its own grid
  against `field_solve.Field` on that grid (a `<dir>/field-0.q` source file makes the renderer solve and write
  `field-0.phi` and its energy ledger).

The renderer weights each splat line by the inverse of its chord through the voxel (a random point and direction
meet a voxel along a chord in proportion to its length; unweighted, a voxel's centre counts most, which biased a
grid commensurate with the brick pitch by 4-5%). Walls take their absorption as sigma_a times the path walked
inside (`wall_response(track=True)`): the same expectation as counting absorbed photons, with far less noise in
clear flesh, which absorbs a few photons in ten thousand per wall.

Results (8 mm voxels, 2304 interior voxels compared):

| check | white ABS (0.81, 0.1) | translucent (0.81, 1.0) | clear-ish (0.90, 2.0) |
|---|---|---|---|
| splat: f, S_v, air m1, air m2, member chord (renderer / proof) | 0.992, 0.993, 1.009, 1.017, 1.002 | same pile, same lines | same |
| sample voxels' D and absorption, worst of 12 x 3 channels | 0.8% | 1.0% | 1.7% |
| the pile's reach, renderer's structure / proof's (mm) | 11.9 / 11.8 | 47.9 / 47.7 | 199 / 198 |
| solve with an occluder: fluence, worst voxel | 8e-8 | | 1.3e-7 |
| solve: energy imbalance; absorbed, leaked, occluded against the reference | 1.4e-10; within 1e-7 | | 8e-11; within 1e-7 |

The flesh here is the renderer's (`SubsurfaceBoundary`'s albedo inversion), so the reaches differ from the table
above, which inverts the classic dipole. Cost on this box at the default budget, 17,576 hollow bricks
(26 x 26 x 26, one union), 120 x 71 x 120 voxels of 3.55 mm, 16 lines each: the build took 12.6 s on three
cores (36 CPU-s; wall-clock and CPU time on this shared box are indicative only), keeps 25 bytes a voxel (24 MiB) and raised the
process's peak by 78 MB; the solve of a point source took 122 conjugate-gradient iterations (0.9 s a channel)
for white ABS and 429 (3.2 s) for clear-ish flesh, with 63 MiB of scratch reused across channels.

## Sources

The field's source is the light from the scene's lights that enters the members' faces from the air between them.
Each splat line, where it crosses a member face out of air, asks the renderer's own subsurface irradiance for the
light arriving there (shadows, Fresnel transmission, the lights the render selects on that part and finish). A
voxel's face area per volume is 2 (sum of w) / (samples h) by the Cauchy formula over its weighted lines, so the
light entering over that area is 2 (sum of w E) / (samples h). Only the share that crosses the member's wall is
carried (the wall response's transmission given entry, `T / (1 - specular)`), and only as far as it goes on to
another face. A member's own method 2 shading draws all the light that enters it: what is turned back near the lit
face and what comes out through it at its far side. What the field adds is that light's journey on to other faces. So
the line is followed through the member it enters and on past it: where it next meets a face across closed air
(another member, or an occluder), the crossing share is placed in the air just before that face; where it leaves into
open air (to the domain's edge), it is the member's own to show and is not carried. Placing the share at the lit face
instead, as stage 5 first did, drew a back-lit member's far face twice (method 2's light through it, and the field's
diffusion of the same light) and let half the share diffuse straight back out of the lit face. `couple` mode of
`engine_check.py` checks the entering light against an independent ray cast over the same faces; `slab` mode checks a
lone back-lit slab (the field adds nothing: its faces give off method 2's light, against the proof's wall response at
normal incidence) and a second slab across a 4 mm gap, lit only through the first (its far face against
`T_n T / (1 - R^2)` from the proof's wall responses).

Results (`slab`, snow flesh 0.9 / 4 mm, 12 mm slabs 160 mm wide, 2 mm voxels; proof R_d 0.526, T 0.433 at normal
incidence): the lone slab's faces give off 0.973 of the entering light against R_d + T = 0.958, its far face 0.410
against T = 0.433, the same with and without the field (with the far-side placement tried first, the far face
gave off 0.231 and the faces 0.893). The second slab's far face gives off 0.229 against 0.268 from the wall responses (0.019 with no field).
The field carries 0.376 of the light entering the first slab against T / (1 - R_F) = 0.461 at the field's mean wall:
each voxel reads its own wall thickness, thicker at the lit face than the slab's mean.

Bridged gaps: a method 2 body with `subsurface { bridge_gaps W }` already carries its light across its own air gaps up to
W as if they were material (the bricks of a wall 0.2 mm apart glow as one block). The field takes such a gap as member
material too, by the same rule (the run along the line, square to the steeper of its two faces, at most W; never more than
16 W along the line): its walls are no interfaces of the averaged medium, no light entering them is a source, and light
crossing a member is followed on across them to the first face across air the bridge does not cross. Counting the gap as
air carried the same light twice. `gappair` mode of `engine_check.py` checks this on two 12 mm snow slabs 0.2 mm apart in
one body lit from behind (bridge 0.25 mm, 2 mm voxels): bridged, the far face gives off 0.328 with and without the field
(one solid slab 24.2 mm thick: 0.349) and the field carries nothing; before the field honoured the bridge it gave off
0.474 with the field, and the faces together 1.327 against the solid slab's 1.056. Unbridged, the field carries the light
across the joint (far face 0.165 against 0.019 without the field). The same holds for a merge body and `bridge_gaps on`.

Closed occluders: medium that light cannot reach without crossing an occluder face (the hollow inside a shell core)
is made opaque. Voxel centres are linked to their face neighbours unless the segment between them meets an occluder,
and medium no chain of links joins to where crossing light is placed (counted only where the place lies on its voxel
centre's side of every occluder: a wall thinner than a voxel splits it, and the links follow centres) or to the
domain's edge (open air) is closed off, so a shell thinner than a voxel no longer leaks the averaged medium into
its inside. A closed-off voxel takes its own occluder's albedo, else its neighbours'. Where both sides of a wall
thinner than a voxel are reached (a 3 mm opaque plate through a figure, with lit air on both sides, at 8 mm voxels),
the face between two medium voxels whose centres it separates is walled in the solve: no light crosses it, and each
side meets it as an occluder face of the material the segment between the centres meets first from that side. Light
crossing a member is placed in a voxel only when that voxel's centre lies on the light's side of every occluder (else
in the voxel where it left the member on the same terms, else it is not carried). A dump writes the walled faces to
`field-N.walls` (one byte per voxel, bit a: its face toward +axis a).

Approximations kept: the crossing share leaves the member diffusely (the splat's isotropic lines, weighted by their
crossing, give a cosine exit distribution), not along each light's own direction; light meeting an occluder first takes
that occluder's albedo where it lands (its face absorbs the rest); members that touch are followed as one body; the
onward line is clipped to the grid's box, not to a concave domain's shape; and the light handed back at a face is
interpolated between voxel centres (and its gradient taken) without the walled faces, so a face within a voxel of a
walled face reads a little of the other side.

## The light handed back

Where the render shades a member face inside a field, it adds the diffusion's outgoing partial current
J+ = phi/4 + J.n/2 there, times the face's Fresnel transmission. phi and J (the mean of each voxel's opposite face
fluxes, with the solve's own Robin faces) are trilinear between voxel centres. A corner off the medium is a ghost
mirrored from its medium neighbours through their Robin faces, so on a planar open face or occluder face the result
is exactly what the solve lets out or sends in there; at concave corners and convex edges it is an average of the
faces' constraints. `couple` mode checks it against an independent evaluator of the same formula and that the light
given off over the grid's open faces equals the solve's leak.

Results (`couple`, translucent flesh, 8 mm voxels): light entering faces 0.990 of the ray cast with the sun, 0.952
for a point light buried in a cavity (0.977 with 64 lines a voxel: a residual of a few per cent there is a known
limit); solve against `field_solve` within 4e-8; exitance against the independent evaluator within 2e-8 of its
largest value; light over the grid's open faces equal to the leak within 1e-9.
