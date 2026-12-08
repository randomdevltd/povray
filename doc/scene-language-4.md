# Scene language 4.0 (`.pov4`)

POV-Ray reads two scene languages:

- **Classic** (`.pov`, `.inc`, anything not listed below): the 3.x template language. Parsed by the
  existing parser, now fed from a lex-once token cache (see [Classic front end](#classic-front-end)).
- **4.0** (`.pov4`, `.inc4`): a new language with no `#` meta-language. The file extension is the
  opt-in; no marker inside the file is needed or accepted. A 4.0 file always runs with language
  version 4.0 semantics (the same defaults a classic `#version 4.0;` scene gets).

Object syntax is kept as close to classic as possible: `sphere { <0, 1, 0>, 1 texture { T } }` is
valid in both. What changes is everything around it: declarations, control flow, macros, includes.

Both languages have Tree-sitter grammars:

| Grammar | Directory | Used by |
|---|---|---|
| classic | `libraries/tree-sitter-pov` | codemod, editor tooling, splice inventory |
| 4.0 | `libraries/tree-sitter-pov4` | the renderer's 4.0 evaluator, codemod tests, editor tooling |

Generated C sources are committed; renderer builds do not run the generator.

## Independent volume lights

Surface and interior light blocks default to 64 samples at every scene version;
an explicit `samples` value overrides this.

Both syntaxes accept `interior { light { pigment { ... } brightness 5 nits
attenuation { power 2 scale 1 } samples 64 } }`. By default the source depends on its object's geometry
and its own pigment, independently of media coefficients and density. A unitless pigment uses
the isotropic geometry reference `j(x) = L * pigment(x) / (4V/A)`; `nits` normalize the
pigment as they do the emission below, so its mean boundary radiance is `L`; this normalizes
source strength, not every nearby receiver reading. The declared emitting region affects this
calibration; unused container padding is not guaranteed to be neutral. Surface
emission is an author-chosen approximation, not exact angular identity. Lumens
normalize generated flux before media attenuation, using the renderer's greyscale convention. `scale_lumens(phi,c)`
takes explicit metres per scene unit; no light unit reads `mm_per_unit`.

Both syntaxes also accept `interior { media { emission rgb <100,40,10> }
light { emission brightness 12 lumens } }` at every scene version. Bare
`emission` selects the full combined RGB emission of the interior's own media,
including density patterns and mixing, and is mutually exclusive with `pigment`.
Absorption, scattering and overlapping objects do not contribute to this source
field. With a unitless brightness the light's emission coefficient is the
media emission times the brightness, `j(x) = B * emission(x)`: the container's size
and shape do not enter, and brightness 1 casts the coefficient the camera integrates
as glow. `nits` state the glow's measured mean radiance at its container boundary:
a volume of total intensity `∫j dV` radiating through boundary area `A` has the
Lambertian-equivalent mean radiance `4 ∫j dV / A`, so
`j(x) = B * emission(x) / (4 ∫Y(emission) dV / A)`, integrated over the prepared field
(density and mixing included) with `A/4 = V/(4V/A)` from the pigment reference; a
uniform white input gives exactly the unitless pigment's `j`. `lumens` distribute a stated flux over
the emission pattern instead. Nonzero nits or lumens over an input whose luminance
integrates to zero, media that emit nothing or a black pigment, are an error. Without the flag, the default pigment remains solid white, with the reference-length
calibration of the volume-light chapter.

`attenuation { power P scale S cutoff C }` names all three values; any may be left out
(power 2, scale 1, cutoff 0.000004) and each may appear once, as may the block. Bare numbers after
`attenuation` are a parse error. The default leaves physical transport unchanged.
`cutoff` leaves the light out at a lit point, with no emitter draws and no shadow
rays, where the most it could add there is below C on the 0 to 1 output scale of
`adc_bailout`. That bound is the light's prepared power, falling with the attenuation
law from the nearest point of the emitter's bounds, so it never depends on the light's
shape or kind. It applies to surface shading, media scattering, subsurface and bounce
preparation alike; `cutoff 0` turns it off.
Interior lights also take `domain_cells N` (once, an integer of 1 to 1000000000),
the cell count of that light's prepared source domain; without it the light takes
the scene's light default, `default { interior { light { domain_cells N } } }` (classic `#default`),
500000 by default, never its medium's count. Surface lights use their own `domain_cells`
for a 2D budget of 4096 nodes per light by default, independent of the volume default, set by `default { light { domain_cells N } }`.
A surface light's budget counts the points it shades; its first look, or its last split, can pass the budget by the points it finds.
The word is contextual. Both defaults can be set together with
`default { interior { light { domain_cells 500000 } } light { domain_cells 4096 } }`,
using the ordinary nested block grammar at every scene version.
Sampling integrates the finite source at every distance. See the volume-light
manual chapter for reference probe readings and numerical preparation limits.

## Prepared grid cell counts

Both syntaxes accept `media { method 4 domain_cells N }`, an integer of 1 to 1000000000
and method 4 only: the cell count of the medium's prepared grid, spread as cubic cells of
width `cbrt(V/N)` over its container's bounding box (whole cells per axis round the count
up by under one layer per axis). The count is scale-invariant: rescaling the scene or
transforming the container keeps the grid's cells and quality. A grid holds at most twice
its `domain_cells`, and is coarsened with a warning past that. Each grid in an interior
follows only its own count: media, the light's source lattice and the refraction field
never share or refine one another's grid. `default { media { domain_cells N } }` (classic
`#default`), beside `mix`, sets the count of media parsed after it, 500000 by default;
its value at the end of the parse, doubled, caps the media's light-aligned optical-depth
tables, 1000000 cells by default. A refraction field has its own `detail` and
`domain_cells` (500000 cells at `detail auto`, its grid capped at twice the count), with
their own `default { refraction { detail D domain_cells N } }`. For cells about `w` units
wide, write the product over the axes of `ceil(extent / w)` of the container's box.
`domain_cells` is contextual.

## Subsurface bodies

An object's `subsurface { domain_cells N bridge_gaps D }` sets its method 2 point budget and the
widest air gap, in millimetres, its light crosses as material. `bridge_gaps on` bridges to the
body's longest diffusion length: in both syntaxes `on` and `off` after `bridge_gaps` are the
words, not the numbers 1 and 0 they evaluate to elsewhere, so `bridge_gaps 1` is 1 mm. Both
words of the block are contextual.

## Lights inside subsurface materials

A volume `light` whose container overlaps a closed subsurface method 2 solid lights it
from within, with no new syntax: the transport is the homogeneous isotropic radiative
transport equation of the material, with exact Fresnel reflection at its boundary, and
takes emission only from the material along a path. Each shaded point traces the buried
light's `samples` times the finish's `light_samples` internal paths; the second count of
`global_settings { subsurface { samples D, S } }` does not reach them.
Where the subsurface block gives the flesh its own colour, the texture pigment is a skin
crossed at the exit, twice at each internal reflection and at the far end of a straight
path through a thin wall. A surface `light { emission }` on the host exports the flux
leaving it, and a `bounce` block exports it in its first order; with both it is exported
once. The host needs homogeneous coefficients (one texture layer, no `volume_sampling`
flesh). A volume light block on an open part (a non-cutting `disc`, or an `inside_vector`
mesh with an open border) stops the parse, and so does one whose container lies inside an
open subsurface mesh's `inside_vector` volume, naming both lines, with or without
`subsurface` in `global_settings`; an open part that holds no light hosts nothing. A
container that is itself the host receives the light's own emission and the `self` share
of its bounce. A `translucency` channel of 0 has no subsurface transport: that channel is
shaded as plain diffuse and gets no internal glow; a negative or non-finite channel is an
error.
Method 2 also averages entry illumination over texture normals across each estimate's
area; exits and internal paths keep the surface normal.

## Scattering fields

`scattering_field { "pile" domain { box { <-10, 0, -10>, <10, 20, 10> } } members tagged { "brick" } model diffusion }`
declares a group of small translucent members to be lit as one body; `scattering_field { member off }` in an
object keeps it out. `domain` is a contextual block name (a block only when `{` follows), so it stays free as a
name, as do the field's other words. The block is parsed and checked; light transport through it lands in later
stages, and until then the parse warns.

## Surface light blocks

Both syntaxes accept `light { ... }` directly on an object. This selects its
surface as a light source; `interior { light { ... } }` continues to select its
volume. No new word is reserved: `light`, `nits` and `lumens` remain contextual.

```
box { <-1,2,-1>, <1,2.1,1>
  light { pigment { rgb <1,0.5,0.2> } brightness 8 nits samples 64 }
}
```

The shared settings are `pigment`, bare `emission`, `brightness`, `samples`,
`shadowless`, `media_interaction`, `media_attenuation`, and photon reflection
and refraction flags. The surface is an outward, one-sided Lambert emitter.
Omitted input is white and omitted brightness is 1 (1 nit for white). Unitless
brightness multiplies the input: radiance is brightness times the pigment RGB, or
times the material's emission under bare `emission`. `nits` scale either input so its
mean radiance over the surface, `∫Y(input) dA / A`, is the brightness; a raw
pigment's values are what a unitless brightness gives. Nonzero nits or lumens over an
input whose luminance integrates to zero are an error.
`lumens` normalizes total generated flux with the renderer's greyscale convention,
before media transport.
Bare `emission` selects the material's pigment times finish emission rather than
an independent light pigment. It does not change the material's appearance.
A light block never adds visible camera emission by itself.
Emission alias preparation supports layered textures, recursive texture maps,
weighted averages, UV mapping and material maps, including pigment opacity and
transmission between layers. Source
pigments cannot depend on ray or camera context, and finish Fresnel or
reflection energy conservation that changes emission by direction is rejected.
Emitted RGB must be finite and nonnegative.

Surface sources require a finite, nonzero surface area. Their light blocks take
only `attenuation { cutoff C }`; the volume light's artistic `power` and `scale`
are an error there. The default cutoff applies to surface and bounce lights too. A `light_source`
does not take a `light` block: both syntaxes stop with `A light block makes a
shape's surface a light; a light_source cannot take one.`
`brightness` is followed by an optional unit written after the number, as in
`brightness 12 lumens`; `nits` and `lumens` are read only there. Surface and
volume lights are not imaged by portals, which divert the light of ordinary
light sources only.

Errors of the block itself carry the file and line (`A light block accepts exactly
one pigment or emission input.`, `Only one surface light block allowed on an
object.`, `A surface light's attenuation accepts only cutoff; power and scale are for
interior lights.`, and for a constant pigment of zero luminance under nits or lumens
`A light stated in nits or lumens requires an input of positive luminance.`); errors found while
the light is prepared (`Surface light input cannot depend on ray or camera
context`, `Surface light emission cannot bake direction-dependent finish
attenuation`) stop the render before tracing and carry no line. The manual's
surface light chapter lists them all.

## Light bounce orders

Surface and interior light blocks accept contextual `bounce` or
`bounce { passes 3 }`. Bare `bounce` requests one bounce order. `passes` must
be a finite positive integer in the unsigned range; zero, negative, fractional
and out-of-range values are errors. A light accepts only one bounce setting,
and a bounce block accepts only one `passes` setting.

`bounce { self 0.05 }` retains five percent of the bounce on its own media.
A scalar or RGB vector (`self <0.1, 0.03, 0>` or `self rgb <0.1, 0.03, 0>`)
sets a finite fraction from 0 to 1 in every channel. Values outside this range
are errors. The default is `on` (1); `off` is 0. `self` may appear at most once.
`bounce { self off }` keeps an interior light's
bounced light off its own container's media, at the camera and in its own next
pass, while it still lights surfaces and other media; the medium's own emission
lights it as before. A surface light takes the same setting: its own object
receives its own emission and the self share of its bounce, which matters only
where it faces itself (a concave or composite shape), while every other object
receives the whole bounce.

A light block emits light of its own only from an explicit `pigment` or `emission`
input. Without one, a block without `bounce` is a solid white pigment light, and a
block with `bounce` is bounce-only: it emits nothing of its own, whatever its
material's or media's emission, and its `brightness` (default 1, physical) multiplies
every order it re-emits. `nits` or `lumens` in a bounce-only block are a parse error,
`A bounce-only light block takes a plain brightness multiplier; nits and lumens need an
emission input.` An explicit input can precede or follow `bounce`.
`bounce`, `passes` and `self` remain free identifiers outside their light-block contexts.

Each pass produces the next scattering order from the preceding order across
sources. A source past its own cutoff produces zero new output; older orders
are not reissued. Authored emission and ordinary lights enter generation zero
once. With an input, brightness and its unit affect primary emission only, while
received indirect energy keeps its transported magnitude; a bounce-only block's
brightness scales each order it re-emits, so light it receives back from itself in
a later pass is scaled again. The final source is
primary emission plus the completed bounce orders. Surface bounce rejects
stochastic `crand` finishes and direction-dependent Fresnel or energy-conserving
reflection attenuation.

A passive source is a light block with `bounce` and no input, `light { bounce }`:
it re-emits only the light it receives from other sources. A bounced surface whose finish uses
subsurface scattering also sends its subsurface light on, which needs subsurface
method 2 (the default from version 4.0). The render stops before tracing, without
a line number, with `Surface bounce cannot prepare stochastic crand diffuse
finishes` and `Surface bounce cannot prepare Fresnel or energy-conserving
reflection attenuation`.

Media methods 1 to 3 and subsurface method 1 stay exactly as they were and take
no part in a light block's light. Parsing stops, naming each line and its file, when
the interior that holds a light block also holds a method 1 to 3 medium of any kind,
or an object with a light block uses a subsurface method 1 finish (`... a light block
needs method 4 media.`, `... a light block needs subsurface method 2.`), when a method
1 to 3 medium scatters while a light block lights media (`... only method 4 media
scatter a light block's light.`), and when any object uses a subsurface method 1
finish in a scene with a light block, which lights surfaces (`... only subsurface
method 2 carries a light block's light.`). A classic medium that only absorbs or
glows stays legal elsewhere, including in the interior of an object with a surface
light; `media_interaction off` on every light block allows classic scattering media.

## Physical scattering in method 4

A `method 4` medium in-scatters light so that a non-absorbing medium returns exactly the
light it removes from a beam: every phase function integrates to 1 over the sphere. Media of
methods 1 to 3 keep the classic formula and glow four times brighter at the same
coefficients, because a light colour stands for the illuminance over pi while the classic
phase factor averages 1, not 1/(4 pi). The classic Rayleigh and Mie haze and murky factors
also average 1.0658, 1.1533 and 1.2468; method 4 normalises them. `extinction 1` is the
physical choice in both. For the classic look in method 4 with isotropic or Henyey-Greenstein
scattering, multiply the scattering colour by 4 and write `extinction 0.25`. Real coefficients
are 3.912/visibility (2% contrast) or 3.0/visibility (5%). The manual's media chapter
(3.7.2.2.5) works three scenes through in real units; they are
`physical_haze_street.pov`, `physical_haze_torch.pov` and `physical_haze_sunbeam.pov`
in `scenes/interior/media`.

## Light and media examples

Each of these is valid in both syntaxes, unchanged, with a camera and a light source around it.

A surface light stated in lumens, and a lantern with an attenuation block (a surface light takes
the cutoff only):

```
// 800 lumens spread over the panel, whatever its size
box { <-0.6, 1, -0.05>, <0.6, 2, 0.05>
  pigment { rgb 1 } finish { ambient 0 emission 1 diffuse 0 }
  light { brightness 800 lumens samples 64 }
}

// lantern: 400 lumens, falling as 1/d^1.5 so it reaches further, with a stricter cutoff
sphere { 0, 0.2
  pigment { rgbt 1 }
  interior { light { brightness 400 lumens attenuation { power 1.5 scale 1 cutoff 0.00001 } } }
  translate y*1.5
}
// a surface light takes the cutoff only; 0 turns it off
box { <-1, 3, -1>, <1, 3.05, 1> light { brightness 5 attenuation { cutoff 0 } } }
```

The volume light that is the media's own glow, with brightness as a gain on its emission:

```
// the light is the glow: each point emits its media emission times brightness
sphere { 0, 0.3
  pigment { rgbt 1 }
  interior {
    media { method 4 emission rgb <4, 1.5, 0.4> density { spherical } }
    light { emission brightness 1 samples 24 }
  }
  translate y*1.5
}
```

Passive surface bounce and volume bounce, two orders each. A light block emits light of its
own only from an explicit `pigment` or `emission`. With neither and no `bounce` it is a solid
white pigment light; with neither and `bounce` it is bounce-only: it emits nothing of its own,
`brightness` (default 1, physical) multiplies every order it re-emits, and `nits` or `lumens`
stop the parse with `A bounce-only light block takes a plain brightness multiplier; nits and
lumens need an emission input.` So adding `bounce` to a block with no input makes it
bounce-only; a white emitter that also bounces writes `pigment { rgb 1 }`. With an input the
units apply to its emission and the bounced orders keep their physical strength:

```
box { <-1.5, -0.1, -1.5>, <1.5, 0, 1.5>
  pigment { rgb <0.8, 0.8, 0.8> } finish { ambient 0 emission 0 diffuse 0.8 }
  light { bounce { passes 2 } samples 8 }
}

sphere { 0, 1 pigment { rgbt 1 }
  interior {
    media { method 4 scattering { 1, rgb 0.3 } emission rgb 2 }
    light { emission brightness 3 lumens bounce { passes 2 } samples 8 }
  }
}
```

A method 4 medium in real units, and the same medium with the classic look:

```
// fog of 150 m visibility: sigma_s = 3.912 / 150 = 0.026 per metre, scene unit 1 m
box { <-20, 0, -5>, <20, 12, 60>
  pigment { rgbt 1 }
  interior { media { method 4 scattering { 5, rgb 0.026 eccentricity 0.7 } } }
}

// the classic look in method 4: scattering colour x 4 and extinction 0.25
box { <-20, 0, -5>, <20, 12, 60>
  pigment { rgbt 1 }
  interior { media { method 4 scattering { 1, rgb 4 * 0.026 extinction 0.25 } } }
}
```

The method rule and nested items are errors at the end of the parse and at the item:

```
sphere { 0, 0.3
  pigment { rgbt 1 }
  interior { media { method 3 scattering { 1, rgb 0.2 } } light { brightness 20 } }
}
box { <-1, 3, -1>, <1, 3.05, 1> light { brightness 5 reflection on } }
```

The first stops with `The sphere light block at line L of F holds the method 3 medium at line N of F; a
light block needs method 4 media.` The second stops with `'reflection' belongs inside the photons block of a light.`

## Lumens

`scale_lumens(Lumens, Metres)` is a built-in function in both languages, typed as a
number, and returns `Lumens / Metres^2`: the value for `brightness V lumens` in
a scene whose unit is `Metres` metres long. It needs finite lumens and a
positive finite length (`scale_lumens takes finite lumens and a positive finite
number of metres per unit.`). It works at every scene version. In classic scenes
the name is a reserved word, not a contextual one, so it cannot also be an
identifier; in `.pov4` it is a built-in name.

## Scene preparation progress

The renderer prints `Preparation plan:` and `Preparation: <phase> ...` information
lines while it prepares a scene, for the phases `parse meshes media atmosphere
lights bounce photons`, ending each with `finished`, and a `stalled` line when a
count stops moving for a minute, naming the objects being gathered during bounce. They are renderer output, not syntax; the
manual's text output section (3.2.7.6) describes them.

## Legacy behaviour at 3.7 and older

Henyey-Greenstein eccentricity outside the open interval (-1, 1) is a parse error
from version 3.8 and a warning in a scene of version 3.7 or older. In such a
scene `refraction off` inside an `interior` is the classic refraction value 0,
not the field block's "off"; `refraction { ... }` blocks work at every version.

## Static checker notes

These are properties of the `.pov4` evaluator and checker, checked against the
renderer:

- An unpinned `fn` parameter that the body uses in arithmetic types as a number,
  vector or colour. `seed()` needs a number, so `fn F(S) { rand(seed(S + 3)) }`
  fails with `Argument 1 of 'seed' must be a number, not a vector or a colour.`
  Convert first: `seed(int(S) + 3)`. `seed()` itself returns a value with no
  static type, so `rand(S)` takes it without a conversion.
- Computed colours in classic map entries need their `rgb`/`rgbf` keyword:
  `color_map { [0 rgb Warm(0.3)] }` for a function returning a vector. A
  vector-typed call there fails with `Expected 'color', < found instead`; a
  variable bound to a colour value (`let C = rgb <1, 0.5, 0.2>;`) is accepted
  as it stands.
- A vector literal takes numbers, not vectors: `<A, 3>` with a two-component
  `A` fails with `A vector component must be a float, not a 2-vector.` Index or
  add instead: `<A.x, A.y, 3>`, `A + <0, 0, 3>`.
- `include` runs wherever a statement can stand, including inside `if`, `for` and
  function bodies, with the included bindings visible afterwards.
- An item of a nested block is accepted only inside that block, as the classic
  parser reads it: `light { reflection on }` fails in both syntaxes with
  `'reflection' belongs inside the photons block of` its light, and
  `light { photons { collect on } }` with `'photons' has no item 'collect'`.

## Independent refraction functions

Both syntaxes accept `interior { refraction { function { -0.03*(2+x) }
function { 0.005*sin(y) } detail 0.06 } }` at every scene version. Each raw
signed scalar function supplies an index contribution. Functions in a block
are summed before preparation; contributions from overlapping interiors add.
The index is the active optical IOR plus that sum, independently of media and
light. Functions preserve negative values and values above one.

A block requires at least one function. `refraction off` disables only that
interior's contribution; it does not clear other interiors' functions. Each
block requires an explicit contribution.
`detail` is auto by default or a finite positive length in scene units and does
not read `mm_per_unit`. Transform the containing object to transform functions.
Ordinary declared pigment functions can be sampled explicitly inside a scalar
function, including an explicitly authored RGB average when desired.

## Bounds framing

`camera { location <4, 3, -8> look_at Subject }` frames the transformed bounds of
the object value `Subject` (bound with `let`, or a classic `#declare`) as declared:
a copy placed elsewhere with `object { Subject translate ... }` is not what gets
framed. `look_at tagged { "subject" }` frames every object placed before the camera
that the tag expression selects, where it was placed. Framing never moves the
camera: it keeps the location written, for every projection, turns to the centre of
the bounds and narrows its field (an orthographic camera may also widen it)
until they fill a fraction of the image: 0.9 by default, or the frame multiplier
written after the target, as in `look_at Subject, 0.8` or
`look_at tagged { "subject" }, 1.1`. A vector `look_at` keeps its point
meaning. A `user_defined` camera, such as `MercatorCamera(...)` from
`projections.inc`, frames by narrowing the range of its `x` and `y` inputs, and a
declared camera takes a target as `camera { Eye look_at Subject }`. See
the manual's [Bounds framing](html/r3_4.html#camera_bounds_framing).

## Tagged selections

`tagged { EXPRESSION }` is an object value: copies of the objects placed so far that
the [tag expression](render-tags.md#tagged-selections) selects, with the containers around
them. It expands once, when the statement holding it runs, so later objects and the tree
it is written in are not in it:

```pov
for (I = 0 to 2) { sphere { x * I, 0.3 tags { "row" } } }
let Row = tagged { "row" };                 // the three spheres placed above
camera { location <1, 1, -6> look_at Row }
object { Row translate y }                  // copies; the originals stay
```

`filter_tags`, `front_filter_tags`, `back_filter_tags`, [`lit_by_tags`](render-tags.md#lighting-by-tags) and `tagged` blocks take the full
tag expression grammar (`&`, `|`, `!`, `any`, `none`, wildcards and parentheses). Its
operators are kept as written; its operands are string values, written as literals, names,
calls such as `concat(...)`, members or indexes, and are evaluated like any other value. `tagged` is a keyword only when a `{` follows it, so it remains free
as a name: `let tagged = 1;` still works.

A camera's `output` item (bare, or `output { size <w, h> window <sc, sr, ec, er> file "name" }`)
renders it as its own view. `output` is a keyword only in a camera; where a name `output` is bound,
a bare `output` is that value, so write `output { }` there. `window` and `file` count only inside
the block.

A `tags` list takes the same values, plus `inherit` and `none`, which follow the
[inheritance rules](render-tags.md#inheritance): `tags { ...Tags, inherit }` keeps the
parent's tags whatever the spread holds. `inherit` stays free as a name outside `tags`.

## Execution model

A 4.0 file is a program that runs **once** to construct the scene. Running it emits *items* into an
*output*; what the output is depends on where the code runs:

| Code runs in | Its output is |
|---|---|
| the top level of a `.pov4` file (or an `.inc4` it includes) | the scene |
| a function body | the function's result (a *fragment*) |
| a block body, e.g. inside `union { ... }` | that block's contents |
| an array literal `[ ... ]` | the array's elements |

An **item** is anything that can appear in a classic block body: a keyword (`translate`, `rgb`,
`hollow`), a value (`<1, 0, 0>`, `2.5`, `"name"`), a block (`pigment { ... }`), or a bracket group
(`[0.5 color Red]`). Statements (`let`, `if`, `for`, `while`, `return`, `include`) emit nothing by
themselves; their bodies emit into the enclosing output.

So a statement **manifests** its result when its output is the scene, and a `let` never manifests:

```pov
let Ball = sphere { 0, 1 pigment { rgb <1, 0, 0> } };   // nothing in the scene yet
Ball                                                    // manifests one sphere
object { Ball translate x * 3 }                         // and a second one
```

At the top level only manifestable items are allowed: objects, `camera`, `light_source`, `background`,
`fog`, `sky_sphere`, `rainbow`, `media`, `global_settings`, `default`, `photons`, `radiosity`. A bare
value or modifier there is an error.

### Functions are components

A function body emits into the function's result; nothing reaches the scene unless the caller puts it
there. Where the call appears decides what happens:

```pov
fn Tree(H) {
  cylinder { 0, y * H, 0.1 pigment { rgb <0.4, 0.3, 0.2> } }
  sphere { y * H, H / 3 pigment { rgb <0.1, 0.5, 0.1> } }
}

Tree(2)                                   // statement at top level: both objects manifest
let T = Tree(3);                          // assignment: nothing manifests, T holds a fragment
union { ...T translate x * 4 }            // spread T's items into a union
union { Tree(1) translate -x * 4 }        // a call in a block body splices its items there
```

A **fragment** is the ordered list of items a call emitted. It behaves as:

- its single item, when it has exactly one and is used as a value (`let V = Perp(A);` where `Perp`
  emits one vector);
- its items spliced in place, when used in a block body, an array literal, or with `...`;
- an error anywhere else (e.g. arithmetic on a two-item fragment).

`return E;` ends the function with result `E`. It is an error to `return` a value after the function
has emitted items. A function that emits nothing and does not return yields `null`.

Lambdas are functions without names:

```pov
let Scale = (S) => S * 2;
let Bump = (P) => { let Q = P + y; Q * 0.5 };   // braces: a body, last items are the result
let Points = map(range(0, 9), (I) => <I, sin(I), 0>);
```

`fn Name(A, B = 1) { ... }` is shorthand for `let Name = (A, B = 1) => { ... };` and binds in the
current scope. Parameters may have defaults. Functions are closures; arguments are passed by value
(arrays and dictionaries are copied on write, so a callee never mutates its caller's array).

### Scope and assignment

- `let X = E;` binds `X` in the current **function** scope (the file is the outermost function).
  Re-running `let X` in the same scope rebinds it. `if`, `for` and `while` bodies do not open scopes.
- `X = E;` assigns to the nearest existing binding of `X` (local, enclosing function, file). It is an
  error if there is none. `A[I] = E;` and `D.K = E;` assign into a container; `V.x = E;` sets one
  component of a vector or colour (a colour channel is rounded to colour precision).
- `global X = E;` binds `X` at file scope from anywhere. This is what classic `#declare` inside a
  macro does.
- `let X;` declares `X` as `null`; `defined(X)` is false while `X` is `null`, so `X = null;`
  plays the part of classic `#undef X`.
- `input X;` and `input X = E;` (top level of a file only) bind `X` at file scope to the value
  supplied with `Declare=X=V` on the command line or in an INI file, or else to the default `E`.
  An input without a default must be supplied. Every `Declare` given to a 4.0 scene must name an
  input; renderer-provided values such as `clock_delta` and `image_width` are exempt.
- A parameter or local always shadows an input or file-scope binding of the same name, wherever the
  function is called from.

An `.inc4` include runs in the including file's scope (as classic includes do).

## Syntax

This chapter is prose; `doc/language-4-grammar.md` is the generated EBNF reference and
`tools/language/grammar/pov4.json` plus `blocks.json` are the machine-readable grammars.
An agent-facing index of every block and item lives in `tools/language/reference/SKILL.md`;
`node tools/language/reference.mjs <term>` prints a card for any block, item or 4.0 word
(exact name first, then a unique near-miss), and `--list` prints the block index.

### Lexical

- Comments `// ...` and `/* ... */` (not nested).
- Numbers as classic: `1`, `.5`, `1e-3`. Strings as classic, same escapes.
- Identifiers as classic; they may not be a reserved word. Reserved words are the classic reserved
  words plus `let`, `fn`, `input`, `return`, `null`, `in`, `step`, `continue`. (`if`, `else`, `for`,
  `while`, `break`, `include`, `global`, `to`, `true`, `false` are already classic reserved words.)
  The 4.0 built-ins `len`, `map`, `push` and `keys` are not reserved: a name resolves to a 4.0
  binding first, then to a classic declaration of that name, then to the built-in. Names starting
  with `__pov4_` are reserved for the evaluator.
- `;` after an item is allowed and ignored. `let`, assignment, `global`, `include` and `return`
  statements end with `;`.
- Indexing and member access take no space before `[` or `.`: `A[I]`, `V.x`. A `[` after a space
  starts a new item, so `[0 color Red] [1 color Blue]` are two bracket groups.
- As in classic, an item that starts with `-`, `+`, `<` or `(` continues the expression before it
  (`x -y` is one expression, `translate -y` is a keyword and a value); separate juxtaposed values
  with a comma when that is not meant.

### Statements

```pov
include "colors.inc4";             // 4.0 include: runs in this scope
include "textures.inc";            // classic include: see "Mixing languages"

let X = 1;   X = X + 1;   global Seed = seed(42);
input Quality = 3;   input Name;   // supplied with Declare=Quality=5 Declare=Name="sky"
fn F(A, B = 2) { A * B }

if (X > 1) { ... } else if (X < 0) { ... } else { ... }
while (X < 10) { ... }
for (I = 0 to 10) { ... }          // inclusive, step 1 (classic #for semantics exactly; afterwards I is 11)
for (I = 0 to 1 step 0.1) { ... }
for (V in Points) { ... }          // arrays, dictionaries (keys), fragments
break;   continue;   return E;
```

Bodies always take braces. There is no `switch`; the codemod writes `if` chains.

### Expressions

| Precedence (high→low) | Operators |
|---|---|
| postfix | call `f(a, b)`, index `a[i]`, member `v.x` `d.key` |
| prefix | `-` `+` `!` |
| multiplicative | `*` `/` |
| additive | `+` `-` |
| relational | `<` `<=` `>` `>=` |
| equality | `==` `!=` |
| logical and | `&&` |
| logical or | `\|\|` |
| conditional | `C ? A : B` |
| lambda | `(params) => expr` / `(params) => { body }` / `P => expr` |

Changes from classic expressions: equality is `==` (classic `=`, with the same epsilon comparison:
`(0.1 + 0.2 == 0.3)` is 1), logical operators are `&&` / `||`
(classic `&` / `|`) and short-circuit when the left operand is a float that decides the result, and
`&&` binds tighter than `||`. Comparisons and logical operators need no parentheses:
`let Ok = A > 0 && A < 2;`, `return A == B;`, `I < 2 ? A : B`, `filter(L, (P) => P > 0)`.
Two places keep them parenthesised so vectors stay unambiguous: a vector component
(`<1, (A > 0), 3>`; `<1, 2 > 1, 3>` is a syntax error), and a bare `<` after an item in any
item list (block and function bodies, the top level, arrays, comprehension bodies), which starts a
vector, so juxtaposed vectors (`box { <0, 0, 0> <1, 1, 1> }`) are two items. There `A > B` needs
nothing, but write `fn Lt(A, B) { (A < B) }` and `[(a < b), 1]`. Everything else keeps classic meaning, including float→vector promotion,
`.x/.y/.z/.t/.red/.green/.blue/.filter/.transmit` members, `x`, `y`, `z`, `t`, `u`, `v`, `pi`,
`clock` and every classic built-in function.

Literals:

```pov
<1, 2, 3>                         // vector: 2–5 components as a value; any number ≥2 as a block item (matrix <...>)
rgb <1, 0.5, 0>                   // colour expressions as classic
[1, 2, 3]  [...A, 4]              // array; spreads
[for (I = 0 to 9) { I * I }]       // comprehension: the array is an output
{ A: 1, "b c": 2, [K]: 3, ...D }  // dictionary; any word, string or computed [string] keys; spreads
null  true  false
```

Any word is a dictionary key, reserved or not (`{ step: 1 }`), and member access takes any word
(`D.step`); on vectors and colours the members are the classic component names.

An array literal is an output, so `if`/`for`/`let` work inside it, and items are separated by commas
or juxtaposition. Arrays have a fixed size once built: `A[I] = E` replaces an element, `push`
returns a longer copy. In a block body a bracket group is emitted as-is, so classic map entries keep
working: `color_map { [0 color Red] [1 color Blue] }`. An array whose elements are all arrays of the
same shape is, for `dimensions`, `dimension_size` and classic SDL, a classic multi-dimensional array:
`array(4, array(10))` has 2 dimensions and reaches a classic include as `array[4][10]`.

Colour expressions: `rgb`, `rgbf`, `rgbt`, `rgbft`, the `srgb` forms and `color`/`colour` are prefix
operators taking the whole following expression, as in classic (`rgb <1, 0, 0> * 0.5`); a colour
value is a 5-component vector rounded to the renderer's colour precision, exactly as a classic
colour identifier. Channel phrases follow classic `Parse_Colour`: `red`, `green`, `blue`, `filter`,
`transmit` (and `alpha`) each take a value and set one channel, after an optional `rgb...`/`color`
part, so `let C = color red 1 green 0.5 filter 0.1;` works in a `let` as in a body. A channel word
with no value is left as a keyword (`transmit all 0.5` in an image map). `filter` directly followed
by `(` is the built-in `filter(A, F)`. A `{` after `=>` always starts a lambda body; write
`=> ({ ... })` for a dictionary.

The conditional operator replaces the mid-expression `#if` splice:

```pov
// classic:  color rgb <1, #if (Hot) 0.2 #else 0.8 #end, 0>
color rgb <1, Hot ? 0.2 : 0.8, 0>
```

A binding may take a run of blocks: `let T = texture { ... } texture { ... };` binds a fragment of
both (a layered texture); `...T` or `T` in an object body emits both, as classic `texture { T }`
does. A classic include or a classic macro call sees the 4.0 file-scope bindings as classic
identifiers: before handing one to the classic parser the evaluator declares every file-scope
binding that changed since (floats, vectors, colours, strings, non-empty arrays, dictionaries,
layered textures, and objects and other handles by copy; functions, `null`, undeclarable blocks
and other fragments are not declared). A macro call inside a block body gets the declarations of
the bindings 4.0 changed since they were last declared, in the body just before it. From then until
the block reaches the classic parser, classic owns those values: a second call in the same block
sees what the first left, unless 4.0 assigns the binding again in between. After a classic include,
a top-level macro call, a macro call used as a value, or a block containing macro calls, floats,
vectors and strings the classic code changed are read back into their 4.0 bindings; other classic
changes are seen only through names that no 4.0 binding shadows.

### Blocks

`keyword { body }` is a block. Its body is an output, so it may contain statements:

```pov
union {
  for (I = 0 to 9) { sphere { x * I, 0.4 } }
  if (Shiny) { finish { phong 1 } }
  ...Extras
  translate y
}
```

A statement's emitted items land where it stands, so `scale if (Big) { 2 } else { 1 }` supplies the
operand of `scale`.

The grammar does not know each block's legal contents; the renderer's object builders check that, as
they do for classic scenes.

A value used as an item in a block body is emitted by kind: a number, vector, colour or string is
emitted as itself; an object becomes `object { V }`; a texture inside `texture { }` is `V`, and so on.
A value directly after the keyword of its own kind is emitted bare (`transform T`), and so is an
object written as the first item of an object block other than a CSG or `light_group`, which
classic reads as a copy to modify (`light_source { Lamp translate y }`); `pigment_pattern { P }`
takes a pigment as `pigment { }` does, and the word after `mix` is a keyword (`mix add`). Values spliced
from a spread or a call are separated by commas, so `sphere_sweep { linear_spline 4, ...Points }`
reads as written; an array must be spread (`...A`), not placed in a body whole. An uncalled
function word in a body is the keyword itself (`filter 0.5`, while `filter(A, F)` is the built-in).

### Progressive photons

`global_settings { photons { method 2 quality (Budget * 2) } }` enables progressive
photons. These method, quality and photon_memory (GB; the older `memory` is deprecated) controls belong to the photon block inside
`global_settings`; object and light photon blocks take transport flags instead. The quality expression must be a finite number greater than zero and at most 16384;
it defaults to 1. `quality` is contextual and stays available as a binding or function name
outside the photon item position. Parenthesized expressions and signed operands work there.
Omitting `method`, or specifying `method 1`, keeps classic photon controls; `quality` requires
method 2 and cannot be combined with `count`, `spacing`, `gather`, `radius`, `jitter`,
`autostop` or `expand_thresholds`. `memory (Gigabytes)` in the same block sets the method 2
photon storage ceiling in GB (10^9 bytes), a finite number greater than zero; like `quality`
it is contextual, accepts expressions, and requires method 2. The `Photon_Memory=GB` option
and the `POV_PHOTON_MEMORY` environment variable override it, in that order. An object's `photons { target W }` takes
a share weight under method 2 (see `doc/progressive-photons.md`). Light color and fade keep
their classic meaning for direct light; method 2 calibrates photon power to them. See
`distribution/scenes/lights/progressive_photons4.pov4`.

### Static checking

Right after parsing, before anything runs, each file is statically checked:

- **Block keywords** are validated against tables generated from the classic parser's
  item loops (`tools/language/grammar/blocks.json`, compiled into the evaluator), so
  `finish { phon 1 }` fails immediately with a located error and, when close enough, a
  "did you mean" suggestion. Blocks without a table are not checked.
- **Types are inferred from usage.** Literals, vectors, colours, arrays, dictionaries
  and functions carry their obvious types; operators and built-ins propagate them;
  a function parameter's type is what every call passes united with what the body does
  with it. A check fires only when a value's type is decidable and disjoint from what
  its position needs — a string added to a number, a member or index on a type that has
  none, a wrong argument count, or a call passing a string to a parameter the function
  uses as a number. Names that resolve to nothing (classic interop) stay unchecked.
- **Inputs are typed like parameters.** An `input` with a default has the default's type,
  so usage that disagrees with it fails where it is used. Otherwise the input's type is
  what the scene's usage allows (united across branches); a supplied value outside it
  fails at the first such use, and one that contradicts the default fails at the
  declaration. A supplied input that nothing reads is a warning; a `Declare` naming no
  input is an error, reported once every file has been checked.
- Untaken branches are checked too: a typo inside `if (false) { ... }` still fails.

### Render-time functions

`function { ... }` and `function(x, y, z) { ... }` blocks keep the classic render-time function
language (they compile to the function VM). Inside them, names bound by `let` to numbers are
substituted as constants and names bound to render-time functions are called, as in classic.
A 4.0 lambda is construct-time only and cannot be called from a render-time function.
Built-in constants (`x`, `pi`, `clock`, ...) are not callable, so `translate x (2)` is an error.
`trace(O, P, D, N)` sets the 4.0 variable `N` to the normal, binding it if needed.
The body uses 4.0 operators; it is lowered to the classic function language (`==` to `=`, `&&` to
`&`, `C ? A : B` to `select(-abs(C), A, B)`, `!C` to `select(-abs(C), 0, 1)`), with `let` floats
substituted as their values. The image-size form `function 300, 300 { pigment { ... } }` is kept
as well.

The fork's portal target block `portal { ... to { ... } }` is a block named `to`; `to` stays a
keyword of `for (I = A to B)` there.

### Built-ins added by 4.0

`len(A)`, `range(A, B[, S])` (inclusive, classic `#for` stepping), `map(A, F)`, `filter(A, F)`,
`push(A, V)` (returns a new array), `keys(D)`, `defined(Name)` (false when unbound or `null`), `debug(S)`,
`warning(S)`, `error(S)`, `array(N[, Fill])`.

## Renderer front end

The renderer picks the 4.0 front end by the input file's extension. It parses each `.pov4`/`.inc4`
file once with `libraries/tree-sitter-pov4`, lowers the tree to a compact internal tree, and runs
it. Plain values (null, floats, vectors, colours, strings, arrays, dictionaries, functions,
fragments) live in the evaluator; everything else is a *handle* to a classic identifier.

Objects and other blocks are still built by the classic parser. The evaluator lowers each
manifested item, and each block bound by `let` (`#declare __pov4_N = ...;`), to classic SDL with
every expression already evaluated, and hands it to the classic parser in order, in the same
parser, so classic defaults, `#version`-dependent behaviour and shared mesh data apply unchanged.
The scene starts with `#version 4.0;`. Arithmetic, vector and string built-ins run natively with
classic semantics; `seed`/`rand` call the classic generator; built-ins that need scene state
(`trace`, `inside`, `min_extent`, `str`, ...) and calls of classic functions, splines and macros
are evaluated by the classic parser (`#declare __pov4_N = <call>`, which needs no `;` there, so a
macro may end with directives after the object it makes) and the result read back.
`global_settings`, `background`, `default`, `photons`, `radiosity` and `interior_texture` cannot be
declared in classic SDL, so binding one with `let` keeps its text and manifests it where used.

Errors in 4.0 code are reported as `file:line:column: message`. Errors the classic parser finds in
lowered SDL point at the file and line of the 4.0 item they came from: lowered SDL is handed over
in batches of up to 1 MiB per file with a line map, so a loop does not split it. Numbers are written
in their shortest round-trip form, infinities as `1e400` and `-1e400`; a NaN is an error.

Limits: the evaluator runs on its own 256 MiB stack (Linux and Windows; elsewhere on the parser
thread's stack). Function calls nest at most 10,000 deep (classic allows about 100 nested macro
calls). Statements, expressions, blocks and nested arrays and dictionaries nest at most 100,000
levels in total, counting every active call and the parse of an `.inc4` included at that point.
`.inc4` includes nest at most 100 deep (each file is parsed once and reused). An array holds at most
256 MiB of values (4,194,304 elements on 64-bit builds), which bounds literals, comprehensions,
`range`, `array` and `push`. `int`, `div`, `chr`, `bitwise_*` and random streams reject values
outside the integer range, and `div` by zero is an error. A long-running 4.0 loop reports parse
progress and can be cancelled like a classic parse. A 5-component vector is printed with `rgbft`
only when it is a colour (from a colour expression or a classic colour identifier); arithmetic,
unary minus and component assignment keep it a colour, comparisons and `!` do not.

Testing aids (not language features):

| INI option | Switch | Effect |
|---|---|---|
| `Pov4_Lowered_File=f.pov` | `+GLf.pov` | write the classic SDL the scene was lowered to; rendering it gives the same image |
| `Pov4_Version=3.7` | `+ML3.7` | run a 4.0 scene under an older language version (image B of the evaluation corpus) |

## Mixing languages

A `.pov4` file may `include` a classic file. The classic file is parsed by the classic parser into
the same scene; its declarations become visible to the 4.0 program by name, and its macros can be
called from 4.0 code (the call is handed to the classic parser at that point: in place inside a
block body, as a scene item at the top level, through `#declare` where a value is needed). A classic
include in a block body is handed over in place too: `union { include "parts.inc"; }`. This lets 4.0 scenes
use the standard include library unchanged. A classic file cannot include a 4.0 file.

## Codemod

`tools/language/codemod/codemod.mjs <in>... -o <out-dir> [--includes classic|convert] [-L dir] [--json report]`
converts well-formed classic files to 4.0 with text edits on the classic tree: directives and operators are
rewritten, everything else (comments, layout, object bodies) is kept byte for byte. A `.pov` input becomes
`.pov4`; with `--includes convert` every include it reaches (scene folder, then `-L` dirs, then
`distribution/include`) becomes an `.inc4` beside it (an include named with `..` or an absolute path is written by its
file name, so nothing lands outside the output folder; names stay unique within each output folder), and includes
that are refused or not found stay classic.

| Classic | 4.0 |
|---|---|
| `#declare X = E;` / `#local X = E;` | `let X = E;`, `X = E;` or `global X = E;` (below) |
| `#declare A[I] = E;` / `D.K = E` | `A[I] = E;` / `D.K = E;` |
| `#macro M(A, B) ... #end` | `fn M(A, B) { ... }` |
| `#if (C) ... #elseif (D) ... #else ... #end` | `if (C) { } else if (D) { } else { }` |
| `#ifdef (X)` / `#ifndef (X)` | `if (defined(X))` / `if (!defined(X))` |
| `#while (C) ... #end` | `while (C) { }` |
| `#for (I, A, B, S) ... #end` | `for (I = A to B step S) { }` |
| `#break` in a loop | `break;` |
| `#switch` / `#case` / `#range` / `#break` / `#else` | `if` chain on the value, or on `let Switch_Value = V;` unless V is a plain name |
| `#include "f.inc"` | `include "f.inc4";` (converted) or `include "f.inc";` (classic) |
| `#debug` / `#warning` / `#error` | `debug(...);` / `warning(...);` / `error(...);` |
| `#default { ... }` | `default { ... }` |
| `#version N;` | removed, with a `#declare V = version;` used only to restore it |
| `#undef X` | `X = null;`, or `let X = null;` / `global X = null;` where 4.0 has no binding to assign |
| `array[N] { a, b }` | `[a, b]`, padded with `null` (or `array(M)` rows for `array[N][M]`) to a literal N or with `...array(N - 2)`; `array[N]` alone becomes `array(N)`, `array[N][M]` becomes `array(N, array(M))` |
| `dictionary { ["k"]: v, .k2: w, [K]: u }` | `{ k: v, k2: w, [K]: u }`; keys that are not plain names or are reserved stay strings |
| `D.step` where `step` is a 4.0 reserved word | `D["step"]` |
| `=` / `&` / `\|` in expressions | `==` / `&&` / `\|\|`, parenthesised where 4.0 precedence would regroup them: classic `&` and `\|` share one left-associative level, as do `=` and `<` |
| `#if` inside an expression | `C ? A : B` (a comparison C keeps its parentheses), parenthesised inside an operator; refused (`splice-precedence`) when a branch would regroup with the operator around it, as in `3 * #if (A) 1 + 2 ...` |
| a single-value `#if` among block items, `scale #if (A) 2 #else 3 #end` | `scale A ? 2 : 3` |
| `<1 2 3>`, `<1, 2,>`, `M(1 <2, 3>)`, `dictionary { ["a"]: 1 ["b"]: 2 }` | `<1, 2, 3>`, `<1, 2>`, `M(1, <2, 3>)`, `{ a: 1, b: 2 }`; an empty argument, `M(1,,3)`, is refused (`empty-argument`) |
| a string with a raw line break | the break written as `\n` |
| `deprecated` on a declaration | dropped |
| identifiers that are 4.0 reserved words | renamed with trailing `_`, as many as make the name unused in the scene and its includes |

Scope follows `Parse_Declare` and the symbol stack. At file level both directives bind in the file:
`let X` unless an earlier unconditional binding in the same or an enclosing statement list makes it `X =`.
In a macro, `#local X` is `let X` (or `X =` after a binding, or for a parameter); `#declare X` is `X =` for a
parameter or a dominating local and `global X =` otherwise. An include's top-level `#local` becomes `let` and is
noted (`include-local`): classic drops it at the end of the include, an `.inc4` leaves it in the includer's scope.
A file-level binding whose name a classic include reads is noted too (`read-by-classic-include`): the classic
include must see the 4.0 binding, as it saw the classic one.

A file is **well-formed** when every directive sits at a statement or block-item boundary, or inside an
expression where it is a complete conditional. Anything else is refused, with `file:line:column`, a reason and
the conversion of that file skipped:

| Reason | Why |
|---|---|
| reasons from `corpus.mjs` | syntax errors, partial macros, file I/O, splices, stray items, ambiguous indexes |
| `by-reference-argument` | a macro assigns a parameter the caller passed as a variable that is read again (classic writes it back; 4.0 passes by value) |
| `dynamic-scope` | a macro reads or `#declare`s a name that is local to a macro calling it (classic resolves names on the call stack) |
| `declare-maybe-local` | `#declare X` in a macro that makes `X` local on some paths only |
| `layered-texture` | `#declare T = texture { } texture { }` has no single 4.0 value |
| `tuple`, `optional-parameter`, `optional-declare`, `scope-prefix` | tuples, `optional`, `local.`/`global.` have no 4.0 form |
| `include-local-shadow` | with `--includes convert`, an include's top-level `#local X` where the scene or another include binds `X` |
| `called-by-classic-include` | a scene macro that a classic include calls back (a classic file cannot call a 4.0 function) |
| `splice-precedence` | see the `#if` row above |
| `array-size` | an array initializer with directives and a size, whose element count is not known |
| `switch-fallthrough`, `break-placement` | a `#case` that runs on into the next, a `#break` that is not the last item of a clause or outside a loop |
| `directive-in-dictionary`, `nested-comment` | no 4.0 form |

## Classic front end

The classic parser keeps its object builders and expression evaluator. Its token source changes:
each file is lexed once into a compact token array (reserved words resolved, identifier names
interned, numbers converted). `#while`, `#for`, macro calls and macro returns move an index into
that array instead of seeking the file and lexing it again.

## Evaluation corpus

`tools/language/eval/eval.mjs` converts every scene under `distribution/scenes` to 4.0 and renders three
images per scene at 160×120 without anti-aliasing (a scene's first animation frame is its `clock = 0` frame):

| Image | What |
|---|---|
| A | the classic scene as shipped |
| B | the converted 4.0 scene, run with the classic scene's language version (`--b-args`, `{version}` is its first `#version`; none passes nothing) |
| C | the converted 4.0 scene, run as 4.0 |

A≠B is a conversion or evaluator defect, unless the converted scene is plainly right and the
original was not (flagged for review, not assumed). B≠C is the effect of 4.0 defaults on that scene;
it is reported for review, since a different image is often the better one.

`eval all --out DIR --povray BIN` runs the three steps; `plan` (convert, list the renders), `render` (local, with
a time limit) and `report` also run alone, so another runner can do the renders in between. Pairs compare pixel
for pixel, alpha included; `noise-level` means no channel differs by more than 8 levels, under 0.5% of pixels by
more than 2, and the mean difference is under 0.5. Each scene is `identical`, `noise-level`, `different`,
`conversion-refused`, `eval-error`, `render-error` or `timeout` (`a-only` when B and C were not rendered);
`DIR/runs/<id>/index.html` shows the flagged ones with A, B, C and diff maps, and `DIR/index.html` lists the runs.

Each render's status records a hash of its inputs: the scene's folder (every file, recursively), the classic files
it includes, the converted files, the options and the binary (`--classic-id` for A, `--bc-id` or the
`--povray` file for B and C). Planning into an existing run drops statuses whose inputs
changed, `--force` also retries errors and timeouts, and `--only` limits which kinds render. A renders are cached
under `DIR/cache` by that hash plus `--classic-id` and reused by later runs, `--only B,C` ones included. Files a
scene reads from elsewhere (an image map in a library folder) are not in the hash.
