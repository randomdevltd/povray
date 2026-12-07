# The `.pov4` scene language: intended final design

Status, 2026-12-07. This document states the whole `.pov4` language as it is meant to end up, so that
implementation can resume against one source. It replaces the decisions scattered across the design discussion,
earlier plans and bug reports, and the two parked branches. Most of the core is
settled by the owner (decisions D12 to D21, section 16). The rest is either proposed here with a reason, or
open and listed directly below with a recommendation. Nothing in the parser has changed yet. Claims about
today's behaviour refer to `performance` at `ba9bddd82` and are cited as `file:line`. The five
contradictions found in the open-issues review are settled in section 17.

## Open decisions

Each needs an answer from the owner before the stage that depends on it (section 20) starts. Every
recommendation below is "yes" to the first option unless stated.

1. **OD-1. Does `union { ...U }` bring U's children along?** Options: yes, children come along (a spread
   copies the whole object, children included); or no, only U's modifiers. Recommendation: yes. It is what
   classic does for `union { U translate x }` (parser.cpp:9664-9675 copies the whole object). Sub-question:
   may more children follow, as in `union { ...U sphere { } }`? Classic has no spelling for that, so the
   lowered text cannot express it until objects are built natively (the native-construction plan). Recommendation: make it an
   error for now, with the fix "nest it: `union { U sphere { } }`", and allow it once native construction
   lands. Section 4.6.
2. **OD-2. Do textures, pigments, finishes and other non-object values attach as `texture { ...T }`?**
   Options: `texture { ...T }`; a keyword plus value, `texture T` (already rejected by the owner, D11); bare `T`, sent by its kind (needs the value's kind to decide where it goes).
   Recommendation: `texture { ...T }`. It is one rule (spread splices a same-kind value into its block),
   and it is what classic `texture { T }` already lowers to. Section 4.5.
3. **OD-3. Do positional values stay bare?** `sphere { C, R }`, `power P`, a colour in `pigment { Red }`.
   Options: yes; or every value needs a word. Recommendation: yes; the slots are fixed by the block, and
   bare values there cannot be confused with children, because these blocks take no children. Section 4.3.
4. **OD-4. Keep both `object { ...Base translate x }` and `Base { translate x }`?** Options: both; only
   the extension form; only the spread form. Recommendation: both. They are defined to mean the same
   thing (section 4.7), so keeping both costs nothing, and the converter can emit the spread form, which
   keeps the classic layout.
5. **OD-5. Does `...` in array and dictionary literals keep concatenating?** Options: yes, `...X` puts X's
   contents into a container of the same kind and any other pairing is an error; or remove it.
   Recommendation: yes. Section 6.
6. **OD-6. Are array literals (with comprehensions) the one place scalars are collected, and is `reduce`
   added?** Recommendation: yes to both. Section 6.
7. **OD-7. Spaces required around the ternary `?` and `:`?** Recommendation: yes. All 257 `?` in both
   corpora are already spaced, so it costs nothing, and it keeps `?` and `:` free for future syntax.
   Section 2.6.
8. **OD-8. Is a function body that both manifests objects and uses `return E` an error?**
   Recommendation: yes, and more precisely: the presence of `return` with a value anywhere in the body
   makes the function a returning function, and then a bare statement that produces an object is an error.
   Three functions in the corpora do both today. Section 5.2.
9. **OD-9. What does a lambda with a braced body return?** Options: (A) the same as `fn`: an array of
    what it manifests, or what it returns; (B) the single value its body produces; (C) braced bodies only
    in `fn`. Recommendation: (A), so `fn` stays plain shorthand for a lambda and there is one rule for
    bodies. Only 5 of 74 lambdas in the corpora have braced bodies; two of them return a number through a
    bare last line and would need `return`. Section 5.3.
10. **OD-10. The sign rule.** A `-` or `+` with a space before it and none after it, following a value,
    starts a new item instead of subtracting: `power -1` is the word and the operand `-1`, and `x -y` is two
    items. Options: adopt; or keep classic juxtaposition and the evaluator's `word -1` split. Recommendation:
    adopt. The corpora have no case where it changes meaning (zero `value -x` sites; the 20 `word -x` sites
    already mean word plus operand). Section 2.5.
11. **OD-11. Operands are single expressions, and their shapes live in the language definition.** Each
    block word records what follows it (nothing, one value, a value list, a mode word, a block), so the
    parser groups a word with its operand; `scale if (Big) { 2 } else { 1 }` becomes `scale Big ? 2 : 1`.
    Options: adopt; or keep the flat item stream, where a statement can supply a word's operand.
    Recommendation: adopt. Two corpus sites use a statement as an operand. Section 4.2.
12. **OD-12. With fragments retired, how are modifier lists passed around?** Options: (A) as
    object-to-object functions (`(O) => O { translate P }`), plus the existing `transform { }` and
    `material { }` values; (B) a new "modifier list" value kind; (C) both. Recommendation: (A). It needs no
    new kind, and the corpus cases inspected fit it. About 15 functions in the corpora manifest modifiers
    today. Section 5.5.

## Contents

1. Terms and labels
2. Lexical rules
3. Values, kinds and shapes
4. Blocks and entries
5. Functions and returns
6. Arrays, dictionaries, comprehensions and built-ins
7. Declarations, scope and inputs
8. Includes and modules
9. Render-time functions and lambdas
10. Tags
11. Execution model: lowering, and what it limits
12. The static checker
13. Diagnostics
14. Classic compatibility and the converter
15. Skein
16. History: which earlier decisions are superseded
17. The five contradictions, settled
18. Map of every open issue
19. The parked branches
20. Implementation order

---

## 1. Terms and labels

Every statement in this document carries one label:

- **Decided** means the owner settled it. The source is cited: "D14" is the fourteenth owner decision of
  the design discussion (section 16 lists them all in order); a named plan or report ("the returns plan")
  is one of the earlier written plans listed in section 1.1.
- **Proposed** means this document recommends it and gives the reason. It needs no separate answer unless
  the owner disagrees.
- **Open** means it needs the owner; it is one of the open decisions (OD-n) above.
- **Today** describes what the code on `performance` does now, verified and cited.

Terms used throughout:

- **Block**: a word followed by braces, such as `sphere { 0, 1 }` or `finish { phong 1 }`.
- **Entry**: one thing inside a block's braces. Section 4 lists the kinds of entry.
- **Word**: a word the language itself defines inside a block, such as `translate` or `phong`. A
  **reserved word** can never be a user name (`sphere`, `translate`); a **contextual word** is a word only
  inside the blocks that list it and may be a user name elsewhere (`quality`, `power`, `output`).
- **Operand**: the value that follows a word, such as `2` in `scale 2`.
- **Positional slot**: a value a block takes by position rather than after a word, such as the centre and
  radius in `sphere { C, R }`.
- **Child-taking block**: a block whose entries may be whole objects that become its members:
  `union`, `merge`, `intersection`, `difference`, `light_group`, `composite`, `clipped_by`, `bounded_by`.
  The top level of a scene file behaves the same way.
- **Kind**: what sort of value something is: number, vector, colour, string, array, dictionary, function,
  null, or one of the handle kinds (object, texture, pigment, finish, normal, interior, media, material,
  transform, camera, and the other classic declarable things).
- **Shape**: whether a function's result is one value or an array. In this design the shape is decided by
  the function's syntax, never by how many items happen to come out at run time.
- **Manifest**: to place something into the enclosing output by writing it as a bare statement. At the top
  level, a manifested object enters the scene; in a function body it becomes part of the function's result.
- **Spread**: `...X`, which puts the contents of X into the place where it is written. What "contents"
  means depends on that place (section 4.5).
- **Extension**: `V { entries }`, a copy of the value V with more entries applied (section 4.7).
- **Fragment**: today's name for the ordered list of items a function emitted, which could be spliced into
  a block. Fragments are retired by this design (D15).
- **Lowering**: what the evaluator does today: it runs the `.pov4` program and turns each block into
  classic scene text, which the classic parser then reads to build the objects (section 11).
- **Corpora**: the 77 `.pov4` and `.inc4` files in the fork and the 47 in a private scene corpus,
  124 files in all. Counts quoted here were measured on both, at `ba9bddd82` and at the private corpus's main branch of the same day.


### 1.1 Earlier plans and reports referred to by name

- **The original language plan**: the plan that created `.pov4` (no `#` language, statements that
  manifest objects, the converter), with its 2026-10-10 follow-up decisions, among them dropping `global`.
- **The returns plan**: a 2026-10-11 plan for function returns (fragments retired, loops comprehend,
  one-or-array branches, typed tuples, destructuring, inference that decides behaviour).
- **The render-time lambdas plan** and **the native function compiler** it depends on: 4.0 lambdas
  compiled for render time.
- **The native-construction plan**: building objects from the tree instead of lowering to classic text.
- **The splice report**: a report in two parts, wrong line numbers in diagnostics from lowered text
  (part 1) and implicit splices of function results (part 2).
- **The texture-splice report**: `...` failing on a single texture.
- **The mode-words plan**: mode words such as `ior off` and `mix add` as storable values.
- **The truthiness change**: strings and null as conditions, `== null` for any operand.
- **The block-table coverage plan**: block tables for `background`, `fog` and the other blocks the
  generator misses.
- **The repeat-rule plan**: one rule for repeated block items.
- **The grouping plan**: a pure grouping construct with no CSG meaning.
- **The light-receivers plan**: lights choosing receivers by tags.
- Others named once: the input change and the parameter-shadowing fix (merged), the vector-literal fix
  (merged), the tag rules, the `look_at` plan, the cache plan, the pipeline plans, the editor-support
  work, the distribution port and its migration notes.
---

## 2. Lexical rules

### 2.1 Comments, numbers, strings

Unchanged from today and from classic: `//` and `/* */` comments (not nested), classic number and string
syntax with the same escapes. A `;` after an item is allowed and ignored. **Decided** (the original language plan; spec
doc/scene-language-4.md:547-563). There is no `#` meta-language at all (grammar.js has no `#` token).

Hex literals and shift operators are not in the language. **Proposed: out of scope for this round**; the private corpus hand-rolls shifts, and `bitwise_and`, `bitwise_or` and `bitwise_xor`
already exist as built-ins (pov4.cpp:101), which the open-issues file missed.

### 2.2 Identifiers and reserved words

An identifier is `[A-Za-z_][A-Za-z0-9_]*` (grammar.js:132). Today the reserved words are the classic
reserved words plus `let fn global input return null in to step continue` (pov4.cpp:862). The 4.0
built-ins `len`, `map`, `push` and `keys` are not reserved; a name resolves to a 4.0 binding, then a
classic declaration, then the built-in (spec :555-558). Names starting `__pov4_` belong to the evaluator.
**Decided** as today, except that `global` stops being a reserved statement word if section 7.2 is
carried out.

Any word, reserved or not, is a dictionary key and a member name (`{ step: 1 }`, `D.step`). **Decided**
(today, spec :624-626).

### 2.3 Touching brackets: calls, indexes and members

A call's `(` must touch the thing being called, as `[` and `.` already must: `F(x)`, `A[I]`, `V.x`. A `(`
after whitespace always starts a new item, a parenthesised value. **Decided** (D12).

Today only `[` and `.` are required to touch (grammar.js:94-97, `token.immediate`); a call's `(` is a
plain token (grammar.js:92-93), which is why `resolution (1+1)` parses as a call. The scanner already
uses touching for one case: a word that is both a built-in and a block word is the built-in only when a
`(` touches it (scanner.c:88 and 107), so `filter 0.5` is the word and `filter(A, F)` the built-in.

```pov
F(x)          // a call
F (x)         // two items: the value F, then the value (x)
scale (2)     // the word scale and its operand (2)
scale(2)      // a call of something named scale: an error, "write scale 2"
```

### 2.4 A word's operand must not touch it

`power(2)` is not `power (2)`, just as `power2` is not `power 2`. A touching `(` always means a call, or
a parameter list in a definition (`fn Name(X)`, `function(x, y, z)`), never a word with its operand. So
`power(2)` is a call of something named `power`; if nothing callable has that name it is an error with
the fix "write `power 2`". This retires today's evaluator rule that a block's word wins over a call.
**Decided** (D13). The owner's check: no reserved word is written with a touching `(` in either
corpus; there is no touching `if`, `for` or `while`; the 105 touching `function(` are render-time
parameter lists, which stay. In the classic distribution scenes a search for common words with a touching `(` (`scale(`,
`rotate(`, `translate(`, `color(`, `rgb(` and others) finds one site; the converter spaces any such site.

Statement words also need the space: `if (X)`, `for (I = 0 to 9)`, `while (C)`, `return (X);`.
**Decided** (D16). The corpora have no unspaced uses.

Parameter lists in definitions touch: `fn Name(X)`, `function(x, y, z)`, `(X, Y) => …`. **Decided**
(D13).

### 2.5 Signs: the `word -1` problem

Today, as in classic, an item that starts with `-`, `+`, `<` or `(` continues the expression before it
(spec :561-563). So `quality -1` parses as the subtraction `quality - 1`, and the evaluator splits it back
into a word and a signed operand when the left side is a word of the block and no name of that spelling
is bound (pov4.cpp:3414-3447 and 3484-3500). That split depends on what is bound at run time, and the
parse tree the editor sees is wrong.

With touching brackets, `(` no longer continues an expression. `<` after an item already starts a vector
(the vector-literal fix). That leaves `-` and `+`.

**Open (OD-10), recommended: the sign rule.** A `-` or `+` that has whitespace before it and none after
it, and follows a value, starts a new item. Everywhere else a sign keeps today's meaning.

```pov
power -1         // the word power, operand -1
translate -y     // unchanged: the word translate, operand -y
A - 1            // subtraction
A-1              // subtraction
A -1             // two items: the value A, then -1 (an error where only one value fits)
<1, -2, 3>       // unchanged: after a comma the sign is unary
```

Reason: it removes the evaluator's split and its run-time dependency, gives a correct parse tree, and
retires the juxtaposition hazard for signs. Cost, measured: in the corpora there are zero sites where a
value is followed by space-sign-operand meaning subtraction; the 20 sites with a word before the sign
(`translate -x`) already mean word plus operand and keep it. The converter writes classic binary
expressions with spaces on both sides, so converted scenes are not affected. Implementation needs an
external-scanner token in `scanner.c`, because tree-sitter cannot see whitespace in grammar rules.

Without the sign rule, the fallback is the parked branch's rule: `word ±expr` is always the word and its
operand when the block's table lists the word, even when a name of that spelling is bound. That is
static (it depends only on the enclosing block), but the parse tree stays wrong.

### 2.6 The ternary operator

`C ? A : B` with spaces around `?` and `:`. **Open (OD-7), recommended yes.** Census: 257 `?` in the
corpora, all spaced; the unspaced `:` found are dictionary pairs. Reason: it costs nothing now, reads
clearly next to dictionary pairs, and keeps `?` and `:` free for later syntax (optional members, a
default operator). The converter emits spaces.

### 2.7 Casing

**Decided** (D19, D20): casing is not enforced, except in the one place of section 2.8 (a bare name
before `{`). Lowercase user names are allowed and encouraged where they read better. The owner's suggested house style, documented but not checked: scalars, and functions
returning scalars or arrays, in lowercase; objects and "component" functions that build objects in title
case.

```pov
let radius = 0.5;                 // a scalar: lowercase
let points = [for (I = 0 to 9) { <I, 0, 0> }];
let Ball = sphere { 0, radius };  // an object: title case
fn Tree(H) { cylinder { 0, y * H, 0.1 } sphere { y * H, H / 3 } }   // a component
```

Whether a casing rule is still needed to tell things apart was checked against the settled model:

- In child-taking blocks, a bare name is always a child. The only unreserved words those blocks accept
  are `light`, `lit_by_tags` and `tagged` (tools/language/grammar/blocks.json, union and the other CSG
  blocks; checked by script), and all three only head a block. The scanner makes `light` a word only
  before `{` (scanner.c:98-106) and `tagged` a tag selector only before `{` (scanner.c:89-97).
  `lit_by_tags` is returned by the scanner as a tag keyword wherever one may appear, with or without a
  brace (scanner.c:89-96), so in practice it is reserved even though it is not in `keywords.json`. So no
  casing is needed there.
- In blocks without children, a bare identifier at the head of an entry is the block's word when the
  block lists it, and otherwise a value in a positional slot or an operand. That is decided by the
  block's table, which is static. No casing needed.
- `word -1` and `power(2)` are settled by the sign rule and touching brackets, not by casing.
- What casing would still buy: a guarantee that future words can never collide with user names, and a
  parse tree that knows words from names without tables. The cost: 12 lowercase `let`s in the corpora
  (nearly all tests that deliberately bind contextual words: `let quality`, `let tagged`, `let output`,
  `let inherit`, `let detail`, `let atmospheric_ior`), and converter renaming of lowercase classic
  names: 65 of the 357 classic distribution scenes that declare anything declare a lowercase name, and
  classic includes export lowercase names such as `f_sphere`.

The accepted remaining risk: a future reserved word can clash with an existing lowercase name. It fails
loudly, as in classic, and the checker warns when a binding has the spelling of a word of a block where
the binding is used. **Decided** (D19, with this document's note).

Today the checker already leans on casing informally: a lowercase unbound identifier in a block is
reported as a near-miss typo of a word, while capitalised names are assumed to be classic values
(pov4.cpp:2022-2066). That stays as a diagnostic heuristic only.

### 2.8 A name followed by `{`

Extension works on any defined value (D19): `Tree { translate x }`, `Foo(N) { … }`,
`D.ball { … }`, `A[I] { … }`. But a lowercase word followed by `{` may also be a language block, and
several block words are not reserved: today the scanner treats `output`, `light`, `bounce` and
`attenuation` as block words only before `{` (scanner.c:98-106), and `tagged` likewise (scanner.c:96).

**Decided** (D20): the JSX-style rule. A bare identifier followed by `{` is an extension only
if it starts with an uppercase letter. A lowercase identifier followed by `{` is always the language's
block; if the language has no block of that name there, it is an error. Calls, members and indexes before
`{` are unambiguous and may be any case.

```pov
let Lamp = light_source { <0, 5, 0>, rgb 1 };
Lamp { translate y }          // extension: uppercase name before {
light { brightness 2 }        // always the surface-light block
let light = 3;                // allowed (casing is not enforced) ...
light { brightness 2 }        // ... but this is still the block, never "extend the value light"
Pick(1) { translate y }       // extension of a call result, any case
lamps[0] { translate y }      // extension of an element, any case
```

Why: new block words can never capture a user's extension, and the scanner's per-word list
disappears into one rule. Without it, `light { }` written to extend a user value named `light` would
silently become a surface light. A lowercase value can still be extended through its kind's block:
`light_source { ...lamp translate y }`.

---

## 3. Values, kinds and shapes

### 3.1 Run-time values

Today a value is one of null, number, vector, string, array, dictionary, function, built-in, fragment or
handle (pov4.cpp:477). A colour is a five-component vector with a colour flag. A handle stands for
anything the classic parser owns (objects, textures, pigments, macros, splines and so on) and carries a
`wrap` string naming its kind, set from the classic token or keyword (pov4.cpp:287-323).

Final: the same, without fragments. **Decided** (D15). Arrays and dictionaries are values with copy
on write; functions are closures. **Decided** (today, spec :515-517).

### 3.2 Kinds

Every handle has a kind: object (with its object keyword, such as sphere or union), texture, pigment,
finish, normal, interior, media, material, transform, camera, colour_map and the other map kinds,
density, fog, rainbow, sky_sphere, and the classic-only kinds (macro, spline, function). **Proposed**:
the kind is part of the value's type for the static checker as well as at run time (section 12). Today
the checker has a single bit for all handles, `TY_HANDLE` (pov4.cpp:186), so it cannot tell an object
from a texture.

### 3.3 Truthiness and null

An empty string is false and any other string true; null is false; `X == null` and `X != null` work for
any operand. **Decided** (the truthiness change, ready, not built).

Colour `==` compares channel by channel and returns a colour, so it cannot be a condition. **Proposed**:
keep, and add a built-in `same(A, B)` returning a number, as the texture-splice report suggests; low priority.

### 3.4 Shapes

A function's result is one value or an array, decided by the function's syntax (section 5.2); a lambda
with an expression body returns that expression's value. **Decided** (D15). No rule anywhere in
the language turns one item into an array or an array of one into an item. **Decided** (D15, which
retires today's one-item collapse in `AsValue`, pov4.cpp:2961-2974).

---

## 4. Blocks and entries

### 4.1 The kinds of entry

Inside a block's braces, each entry is one of:

1. **A word with its operand**, if it takes one: `translate x`, `phong 1`, `hollow`, `mix add`.
2. **A literal block**: `pigment { … }`, `sphere { … }`.
3. **A positional value**, in blocks with positional slots: the `0, 1` of `sphere { 0, 1 }`.
4. **A child**, in child-taking blocks only: a bare object value, a bare array of objects, or a bare call
   returning either.
5. **A spread** `...X` (section 4.5).
6. **A statement** (`if`, `for`, `while`, `let`, assignment, `include`), whose bare statements put
   entries into the block. `if (Shiny) { finish { phong 1 } }` is fine.
7. **A bracket group** `[…]`, kept for classic map entries: `color_map { [0 color Red] [1 color Blue] }`.
8. **A comma**, kept as a separator where the block uses commas.

**Decided** in substance (D14 and D17). The exact list is **Proposed** here.

### 4.2 Words and their operands

A bare identifier at the head of an entry is the block's word when the block's table lists it, whether
or not a name of that spelling is bound; the checker warns when a binding is passed over. **Decided**
(D3, the one shared rule; implemented on the parked spread branch). This retires the special cases
on `performance`: the photon `quality`, `memory` and `photon_memory` rewriting (pov4.cpp:1075-1171), the
`word -1` split (pov4.cpp:3414-3447, 3484-3500), the rule that a bound `tagged` or `output` wins over the
word (pov4.cpp:3473-3478), and the per-word cases for `mix`, `light_samples` and `refraction off`
(pov4.cpp:3474-3477, 3553-3558).

**Open (OD-11), recommended: operand shapes in the language definition.** Today a block's items are a
flat stream: a word's operand is simply the next item, and nothing groups them (spec :678-679, "`scale if
(Big) { 2 } else { 1 }` supplies the operand of `scale`"). The proposal: `tools/language/grammar`
records, for each word of each block, what follows it: nothing (`hollow`), an optional value (`hollow
on`), one value (`scale V`), a value list (`look_at O, 0.9`), a mode word (`mix add`),
or a value then a mode word (`light_samples 1 full`). The evaluator then groups each word with its operand
at parse time.

- An operand is a single expression. Use the ternary operator for a choice: `scale Big ? 2 : 1`. A
  statement cannot supply an operand. Corpus cost: two sites (`tests/pov4/control.pov4:19`,
  `tests/pov4/interop.pov4:10`, the latter `mix if (Blend) { replace } else { add }`, which becomes
  `if (Blend) { mix replace } else { mix add }`).
- The position after a word that takes an operand is an operand position, so a bound name there is a
  value even if it shares a word's spelling: `look_at output` looks at the value named `output`. This is
  static (it depends on the block and the previous word only), unlike the parked branch's "right after a
  keyword, a bound name is the keyword's value", which depends on what happens to be bound.
- The same table can carry the repeat rule (the repeat-rule plan: a single value given again replaces, a single block
  given again is changed in place, a list item appends), so both land together (section 20).

Reason: it gives one tree for editors, checker and evaluator; it removes the checker's lost operand state
after an `if` whose body ends in a bare word (finding H3 of the first review of the parked branch); and the converter already writes single-value
`#if` operands as ternaries (spec :839).

Mode words (`mix add`, `ior_mix mean`, `interface_texture blend`, `refraction off`) stay words of their
block. Making them storable values is the mode-words plan, **out of scope for this round**: it needs an enum or symbol
kind and is not needed by anything here. The shadowing half of the mode-words plan is answered by the shared word
rule.

### 4.3 Positional slots

Blocks with positional slots take bare values there: `sphere { C, R }`, `box { A, B }`,
`cylinder { A, B, R }`, `text { ttf F S 1, 0 }`, `polygon { N, P1, P2 }`, `light_source { P, C }`,
`tags { "a", T }`, `reflection { 0.1, 0.5 }`, and the colour in `pigment { Red }`. **Open (OD-3),
recommended yes.** The parked entry branch already lists these blocks (`VALUE_BLOCKS` in
`tools/language/grammar/blocks.mjs` on `beb686c7e`): bicubic_patch, box, cone, cubic, cylinder, disc,
height_field, julia_fractal, lathe, lemon, light_source, ovus, parametric, pigment, plane, poly, polygon,
polynomial, portal, prism, quadric, quartic, smooth_triangle, sor, sphere, sphere_sweep, superellipsoid,
tags, text, torus, triangle, irid, reflection, scattering.

A positional slot takes numbers, vectors, colours and strings, unless the language definition says it
takes a handle kind: the object at the start of `portal { }` (classic reads an object there,
parser.cpp:3235-3238) is such a slot, and is treated as the one child of a one-child block (4.4). Any
other handle placed bare in a block without children is an error that says where it belongs.

```pov
sphere { C, R }                    // positional values
sphere { C, R Glossy }             // error: "a texture goes in texture { ...Glossy }"
pigment { Red }                    // Red is a colour: the colour slot
pigment { CoalPigment }            // error: "a pigment is spread: pigment { ...CoalPigment }"
pigment { ...CoalPigment }         // a copy of CoalPigment
```

Whether `pigment { X }` is valid depends on X's kind: a colour fills the slot, a pigment is an error.
Both checks are only errors; X's kind never selects between two valid meanings, so this does not make
behaviour depend on inference (section 12.3).

### 4.4 Children and the top level

In child-taking blocks and at the top level of a file, a bare object, a bare array, or a bare call
returning either adds children (at the top level, objects in the scene). Every element of an array must
be an object or an array of objects (nested arrays flatten, **Proposed**); null adds nothing. A bare
value of any other kind is an error. **Decided** (D14).

```pov
union {
  Ball                       // one child
  Tree(2)                    // a component: its array of objects, all as children
  for (I = 0 to 3) { Ball { translate x * I } }
  Lamps                      // an array of light_sources
  translate y
}
Forest                       // at the top level: every object in the array enters the scene
```

The top level also takes the scene blocks (`camera`, `global_settings`, `background`, `fog`,
`sky_sphere`, `rainbow`, `media`, `photons`, `radiosity`, `default`) and handles of those kinds placed
bare (today, pov4.cpp:138-141 and 2858-2899). **Decided** (today).

Child-taking blocks: `union`, `merge`, `intersection`, `difference`, `light_group`, `composite` (today's
`kChildKeywords`, pov4.cpp:135-137), and `clipped_by`, `bounded_by`, which take objects in classic and
have no table in `blocks.json`. **Proposed**: list them explicitly in the language definition, and add
the `object`-taking single slots of `portal`, `looks_like` and `projected_through` as one-child blocks.

### 4.5 Spread

`...X` puts the contents of X where it is written. Its meaning depends on the place, by one rule:
**X's contents go into a container of the same kind; every other pairing is an error.**

| Where `...X` stands | X must be | Effect |
|---|---|---|
| a block of kind K (`object`, `sphere`, `texture`, `pigment`, `finish`, `normal`, `interior`, `media`, `material`, `transform`, `camera`, `light_source`, a CSG) | one value of kind K; for `object`, any object | X's properties, as a base the following entries modify |
| a child-taking block | one object of the same CSG kind (OD-1) | its properties (and children, OD-1) |
| a block with a positional value list (`tags`, `polygon`, `sphere_sweep`, `prism`, `lathe`, `sor`, mesh lists) | an array of values | its elements as positional values, comma-separated |
| an array literal | an array | its elements |
| a dictionary literal | a dictionary | its entries |
| call arguments | an array | its elements as arguments |
| the top level | nothing | an error: "place it bare" |

Spreading null adds nothing, and an empty spread swallows the comma after it, so
`tags { ...None, inherit }` stays a list (today, pov4.cpp:3396 and 3449-3459). Spreading a number,
vector, colour or string is an error. **Decided**: splicing an object's properties always needs `...`,
the base object included (D14); scalar spreads are errors (D2); in child-taking blocks `...X`
on an array is an error (D14). **Open**: the same-kind rule for textures and other values (OD-2),
and for arrays and dictionaries (OD-5). **Proposed**: the positional-list row, which is today's behaviour
(spec :689-691, `sphere_sweep { linear_spline 4, ...Points }`).

```pov
object { ...Base translate x }          // replaces classic object { Base translate x }
texture { ...Mat(c) finish { phong 1 } }   // a copy of Mat(c)'s texture, with a finish
union { ...U rotate y }                 // a copy of U, rotated (children included, OD-1)
union { ...Trees }                      // error: "an array adds children bare: union { Trees }"
sphere { 0, 1 ...T }                    // error: "a texture is spread inside texture { }"
polygon { len(P), ...P }                // positional values
[...A, 4]   { ...D, k: 1 }   F(...Args)
```

A spread of a value whose kind differs from the block's is an error even where classic would accept it:
classic `sphere { B }` with B a box silently returns a copy of the box (Parse_Object_Id ignores the
outer keyword, parser.cpp:9664-9675). `object { ...B }` is the kind-neutral form. **Proposed.**

Today `...` takes only arrays and fragments, and fails on a single value with "Cannot splice a %s"
(pov4.cpp:3381-3399), the bug recorded in the texture-splice report.

### 4.6 What a CSG spread brings

**Open (OD-1).** Lowering `union { ...U translate x }` to classic `union { U translate x }` copies U
with its children and applies the modifiers (parser.cpp:9664-9675), so "children come along" falls out
of the lowering. But classic stops at the modifiers: `union { U sphere { } }` fails, because after the
copy only modifiers are read (an enumeration made for this design confirmed it with stock 3.7). So adding children
after a spread has no classic spelling. Lowering it as nesting, `union { object { U } sphere { } }`,
gives the same geometry for union, merge, intersection and difference, but U's own texture and interior
would then apply only to U's old children, not to the new one. Recommendation: an error for now, with the
fix "nest it", and allow it once objects are built natively (the native-construction plan).

### 4.7 Extension

`V { entries }` is a copy of V with the entries applied. It is defined as `K { ...V entries }`, where K
is V's kind keyword, so every rule of section 4.5 applies. V may be a name (starting uppercase, 2.8), a call, a
member or an index. **Decided** (D5, D17, D19).

```pov
let Shiny = Mat(c) { finish { phong 1 } };     // a texture
Ball { translate x }                            // an object
Tree(3) { translate x * 4 }                     // an array: applied to every element
```

If V is an array, the entries apply to each element, and the result is an array of the extended copies.
The entries must be valid for every element's kind. **Decided** (D17). The owner's wording is
"checked at parse time through static typing". **Proposed** precise form: the run-time check is the rule;
the static checker reports a violation early whenever the elements' kinds are known, and stays silent
when they are not (elements from classic macros, for example). Reason: if acceptance depended on what the
checker could infer, a gap in the checker would reject a scene that runs, which is the behaviour change
this design rules out (section 12.1).

Extension of a number, vector, string, dictionary or function is an error. For dictionaries use
`{ ...D, k: v }`. **Proposed.**

Both `object { ...Base translate x }` and `Base { translate x }` stay. **Open (OD-4), recommended yes**;
they are the same by definition.

In an item list, an uppercase name, call, member or index followed by `{` is always an extension; to
place a value and then a dictionary, separate them with a comma. This only matters inside array literals. **Proposed.**

### 4.8 Edge cases

**Positional values against a value of the block's own kind.**

```pov
sphere { C, R }                  // C and R are positional values
pigment { Red }                  // colour slot
pigment { ...P }                 // a copy of pigment P
pigment { ...P scale 2 }         // modified copy
let P2 = P { scale 2 };          // the same, as a value
```

**Textures, pigments and finishes as values** (OD-2):

```pov
let Mat = (C) => texture { pigment { rgb C } finish { phong 0.5 } };
sphere { 0, 1 texture { ...Mat(<1, 0, 0>) } }
sphere { 0, 1 texture { ...Mat(<1, 0, 0>) finish { phong 1 } } }
sphere { 0, 1 Mat(<1, 0, 0>) }      // error: "a texture goes in texture { ...Mat(…) }"
let Layered = texture { … } texture { … };   // a layered texture, as today (pov4.cpp:1305)
object { ...O texture { ...Layered } }       // both layers, as classic texture { T } does
```

**`...U` with a CSG** (OD-1): see 4.6.

**Modifier lists as values, now that fragments are gone** (OD-12). Today
`let E = [translate x, rotate y]; object { O ...E }` fails with "'translate' is not a value" (the original language plan, under Remaining), and a literal `{ translate y }` is a dictionary (the texture-splice report). Final:

```pov
let E = transform { translate x rotate y };   // transforms: a transform value
object { ...O transform E }
let Look = (O) => O { texture { ...Paint } translate P };   // anything else: object to object
Look(Ball)
```

A library in the private corpus has an `each` hook that returns modifiers
today and pads them with `scale 1` so the fragment is never a lone texture. It becomes an
object-to-object function: `(Brick, P) => Mod3(P) == 0 ? Brick { translate -P scale 0.86 translate P } : Brick`.

**`if` without `else` in a manifesting body.**

```pov
fn Maybe(C) { if (C) { sphere { 0, 1 } } }
union { Maybe(Show) Ball }        // adds zero or one sphere, then Ball
let M = Maybe(Show);              // always an array, of length 0 or 1
object { ...Maybe(Show) }         // error: an array cannot be spread into an object block
fn One(C) { if (C) { return sphere { 0, 1 }; } return null; }   // one value or null
```

**`...` in array and dictionary literals** (OD-5): `[...A, ...B]` concatenates arrays,
`{ ...Defaults, ...Opts }` merges dictionaries with later keys winning. Dictionary spread already works
(pov4.cpp:3893-3896; checker pov4.cpp:2102), which settles the open-issues question of whether it works.
The private corpus copies keys by hand in three places; those can
become spreads.

**`tagged { }` against a value named `tagged`.** `tagged` followed by `{` is always the tag selector
(scanner.c:96; the uppercase rule of 2.8 makes that general). A value named `tagged` can be placed bare, used as
an operand or spread, but not extended by name.

```pov
let tagged = 1;
object { Row translate y scale tagged }   // operand position: the value 1
let Row = tagged { "row" };               // the selector
```

**The bare `output` in a camera.** `camera { … output }` is always the camera's `output` item, even if a
name `output` is bound; `look_at output` (operand position) is the value. This reverses today's rule,
where a bound name wins over the bare word (pov4.cpp:3473-3478; spec :443-445). **Decided** (D3; the
parked branch implements it). The checker warns at `let output` that the camera word shadows it.

**The photon `quality` and `memory` words.** They are words of `global_settings { photons { } }` with one
numeric operand: `quality 2`, `quality (Budget * 2)`, `quality -1` (an error from the classic check,
since quality must be positive). `quality(2)` is a call. The special lowering (pov4.cpp:1075-1171) goes.
`memory` stays a deprecated spelling of `photon_memory` that the `.pov4` updater renames. **Decided**
(D3, D13).

**`word -1`.** With the sign rule (OD-10), `power -1` is the word and `-1`. Without it, the shared word
rule decides it from the block's table (section 2.5).

**Calls made for their effect.** `debug(…)`, `warning(…)` and `error(…)` return null, so as bare
statements they add nothing anywhere.

---

## 5. Functions and returns

### 5.1 Definitions

`fn Name(A, B = 1) { body }` binds a function in the current scope; parameters may have defaults;
functions are closures with lexical scope; arguments pass by value, containers copied on write.
**Decided** (today, spec :515-517; the original language plan).

### 5.2 What a function returns

- A function whose body contains `return` with a value (anywhere, outside nested functions and lambdas)
  is a **returning function**: its result is the value returned, or null if it ends without returning.
- Any other function is a **manifesting function**: its result is always an array of the objects its
  bare statements produced, even if that is one object or none (a bare array or a call returning one
  adds its objects, as in 4.4). **Decided** (D15).
- Only renderable objects (what the top level accepts) may be manifested by a function body. A bare
  statement producing a number, vector, string, dictionary, texture or other non-object value in a
  function body is an error with the fix "return it". **Decided** (D17).
- In a returning function, a bare statement producing an object or array is an error. **Open (OD-8),
  recommended yes.** Bare statements producing null (effect calls) are fine in both kinds.

The shape is fixed by the text of the body, so rewriting a function can never quietly switch its result
between one value and an array; and the checker never decides it. This replaces the returns plan's "a branch
returns one or many" and today's fragment with its one-item collapse (pov4.cpp:4311-4332, 2961-2974).

```pov
fn Tree(H) {                                   // manifesting: always an array
  cylinder { 0, y * H, 0.1 }
  sphere { y * H, H / 3 }
}
fn Trunk(H) { return cylinder { 0, y * H, 0.1 }; }   // returning: one object
fn Area(R) { return pi * R * R; }                    // returning: a number
fn Bad(R) { pi * R * R }                             // error: "a function manifests only objects; return it"
```

Corpus cost (a rough classification of the 297 `fn` definitions in the corpora; the exact census is part
of stage 4): about 210 already use `return` only; about 25 manifest only objects and keep their meaning,
now always an array; about 30 produce a number, vector or name through a bare last statement and need
`return`; about 15 manifest modifiers and become object-to-object functions (OD-12); 3 both manifest and
return (OD-8).

### 5.3 Lambdas

`(A, B) => expression` returns the expression's value: one value, or an array if the expression is an
array literal. **Decided** (D15).

A braced body, `(A) => { … }`: **Open (OD-9), recommended (A): the same rules as `fn`.** Then `fn Name(…)
{ … }` stays shorthand for `let Name = (…) => { … };`. A single object is written as an expression body:
`(P) => texture { pigment { rgb P } }`. The two braced lambdas in the private corpus that end in a
bare number need `return`.

A `{` after `=>` always starts a body; write `=> ({ … })` for a dictionary. **Decided** (today, spec
:641-642).

### 5.4 Fragments are retired

There is no fragment value, no fragment literal, and no implicit splice of a call's result anywhere.
`[F()]` is a one-element array holding F's result; `[...F()]` splices it. **Decided** (D15;
the splice report for arrays). Today arrays splice fragments implicitly (pov4.cpp:2914-2926) and block bodies do too
(pov4.cpp:2809-2812, CallEmit at 4203-4248).

A binding may still take a run of blocks, `let T = texture { } texture { };`, which is a layered texture
value, not a fragment. **Decided** (today, pov4.cpp:1305). Converting classic layered-texture declares is
then possible and the converter's `layered-texture` refusal is stale (the original language plan, the distribution port). **Proposed**:
convert them.

### 5.5 Modifier lists

**Open (OD-12).** See 4.8. Reason for recommending object-to-object functions: they need no new value
kind, compose by ordinary calls, and each modifier is checked where it is applied, against a known
object kind.

### 5.6 Later

- Destructuring, `let [A, B] = F();` (the returns plan). **Proposed: later**, as plain array destructuring.
  The returns plan's typed tuples are retired; an array is enough.
- Pipelines (the pigment-pipeline plan, the expression-pipeline plan). **Out of scope**; they interact with extension syntax and need their own
  design.

---

## 6. Arrays, dictionaries, comprehensions and built-ins

An array literal's body runs like a block body, and every bare value it produces becomes an element: this
is the one place scalars are collected by manifesting. **Open (OD-6), recommended yes.**

```pov
[1, 2, 3]
[for (I = 0 to 9) { I * I }]               // comprehension
[for (P in Points) { if (P.y > 0) { P } }] // filter by comprehension
[...A, 4]
```

Arrays have a fixed size; `A[I] = E` replaces an element and `push` returns a longer copy (spec
:627-629). Dictionaries: `{ k: v, "s": v, [expr]: v, ...D }`. **Decided** (today).

Built-ins today include `len`, `range`, `map`, `filter`, `push`, `keys` and no `reduce`
(pov4.cpp:115-123). **Proposed** additions:

- `reduce(A, F, Init)` (OD-6), because comprehensions cannot carry a running value.
- `has(D, K)` and `get(D, K, Default)`, because the private corpus has seven hand-written helper
  families for exactly this, with about 276 call sites.

Quadratic appends (`X = [...X, item]`, arrays copied on write) are **out of scope** here; they are an
evaluator performance matter.

String formatting and `assert` are **out of scope** for this round.

---

## 7. Declarations, scope and inputs

### 7.1 Bindings

- `let X = E;` binds X in the current function scope; the file is the outermost function. `if`, `for`
  and `while` bodies open no scope. **Decided** (today, spec :521-523).
- `X = E;` assigns to the nearest existing binding; an error if there is none. **Decided** (today).
- `let X;` declares X as null; `X = null;` replaces classic `#undef`. **Decided** (today).

### 7.2 `global`

`global X = E;` binds at file scope from anywhere (spec :526; grammar.js:56; pov4.cpp:3125-3129).
**Decided: remove it** (the original language plan, owner, 2026-10-10: "Drop `global`"). The decision was never carried out;
this document settles the contradiction in its favour (section 17). Replacement:

- at a file's top level, including inside `if`, `global X = E;` is exactly `let X = E;`;
- inside a function, assigning an existing file-scope binding is plain `X = E;`;
- creating a file-scope binding from inside a function is replaced by declaring it at the top
  (`let X;`) and assigning it.

Corpus cost: 72 `global` statements, 64 of them in 19 files of the private corpus. All that were inspected are
either top-level settings before an include (one scene sets 26 in a row),
library defaults (`if (!defined(Flag)) { global Flag = true; }`), or assignments to file-scope counters
that are already declared. The codemod rewrites them mechanically. The one place `let` and `global`
differ is an `.inc4` included from inside a function, whose top-level `let`s are then local; that is the
module question (section 8).

The converter today emits `global X =` for `#declare X` in a macro (spec :847-848). It must instead
hoist `let X;` to the top of the file and assign. **Decided** (the original language plan describes exactly this).

### 7.3 Inputs

`input X;` and `input X = E;` at the top level of a file bind X from `Declare=X=V`, or the default.
An input without a default must be supplied; a `Declare` naming no input is an error. Parameters and
locals shadow inputs. **Decided** (the input change, the parameter-shadowing fix, merged).

Inputs may be declared at the top level of an `.inc4` as well as the main file: Lower enforces "the top
level of a file" (pov4.cpp:1315), and the private corpus relies on library inputs.
**Proposed**: keep, which settles the original language plan's unconfirmed "main file only" proposal against it.

Knowing whether an input was supplied, structured inputs, and input metadata are **out of scope** here
(open-issues section 6).

### 7.4 What the checker must not do

The checker types a name by its first binding in the file, so a function reading an input that the scene
later rebinds can fail statically though it runs. Under section 12.1 that is a checker defect to fix,
not a language rule. **Proposed.**

---

## 8. Includes and modules

`include E;` runs the file where the statement stands. A `.pov4` or `.inc4` include runs in the including
scope; a classic include is handed to the classic parser after the 4.0 file-scope bindings are declared
to it, and floats, vectors and strings it changes are read back (spec :537, :651-663). A classic file
cannot include a 4.0 file. **Decided** (today).

A module system (an include with its own namespace and explicit exports) is **out of scope for this
round**; nothing in this design depends on it. Computed include names and dependency declaration
(the cache plan) are out of scope too. The `#version` leak between classic includes and 4.0 files (open-issues
section 8) is a classic-front-end matter, also out of scope.

---

## 9. Render-time functions and lambdas

`function { … }` and `function(x, y, z) { … }` blocks keep the classic render-time function language,
written with 4.0 operators and lowered to classic function source; `let` numbers are substituted as
constants (spec :734-748). A 4.0 lambda cannot be called from a render-time function today (spec :739).
**Decided** (today).

The render-time lambdas plan (not started; it depends on the native function compiler): a 4.0 lambda compiles to a render-time
function, with vector parameters, scope frozen at construction, mutation of outer values a parse-time
error, and capped recursion. **Decided** by the owner in the render-time lambdas plan, not scheduled. It is the corpus's
biggest pain (133 `function` lines and 43 `select(` duplicating parse-time code). It does not depend on
anything in this design, and nothing here blocks it.

`trace(O, P, D, N)` writes the normal into N, an output parameter in a language that otherwise passes by
value. **Proposed: later**, a form that returns `{ point, normal }` or null; keep the classic form for
the converter.

---

## 10. Tags

`tags { … }`, `filter_tags`, `front_filter_tags`, `back_filter_tags`, `lit_by_tags` and `tagged { }` keep
their current semantics (doc/render-tags.md; the tag rules). Filter blocks take the tag-expression grammar
(grammar.js:112-126). `tagged { E }` is an object value: copies of the matching objects placed so far
(spec :422-435). **Decided** (today).

How lights choose receivers (the light-receivers plan) and reading an object's own tags are **out of scope**; the light-receivers plan's
`!self` term lives inside the tag-expression grammar and does not interact with this design.

---

## 11. Execution model: lowering, and what it limits

Today the evaluator runs the program once and turns every block into classic text, which the classic
parser reads and builds, in batches with a line map (spec :756-797; LowerBlock at pov4.cpp:3572). So a
`.pov4` form exists only if its meaning can be spelled in classic text. The native-construction plan wants native
construction instead: the evaluator builds objects from the tree. **Decided** that this is the direction
(the native-construction plan), not scheduled; its options (a), (b), (c) are unevaluated.

Every form in this design was checked for a classic spelling:

| Form | Lowered to | Exact? |
|---|---|---|
| `K { ...V entries }`, one value of kind K | classic `K { V entries }` (the classic base slot) | yes |
| `object { ...V entries }` | classic `object { V entries }` | yes |
| `V { entries }` | as `K { ...V entries }` | yes |
| `V { entries }` with V an array | one copy per element | yes |
| a bare object child | `object { V }` (today, pov4.cpp:2823-2826) | yes |
| a bare array or a call returning one | one `object { E }` per element | yes |
| `union { ...U }` with modifiers only | classic `union { U … }` | yes, children included |
| `union { ...U sphere { } }` | none | no: an error until native (OD-1) |
| `...A` in a positional list | comma-separated values (today) | yes |
| touching brackets, the sign rule, spacing rules | parse-level only | yes |
| operand grouping (OD-11) | the same text as today | yes |

So this design can land entirely on the lowering path. **Proposed**: no new form may be added that has no
classic spelling until the native-construction plan lands; each such form waits, as `union { ...U A }` does.

Two consequences of lowering that stay: classic macros called inside a block run when the block is built,
after later 4.0 code (the original language plan, under Remaining: the `isocacti` ordering); and the scene-querying built-ins
(`trace`, `inside`, `min_extent`) round-trip through the classic parser.

---

## 12. The static checker

### 12.1 Its role

The checker runs after parsing and before anything executes. **Proposed principle**, which every rule in
this design was checked against: **the checker only reports errors early. It never changes what a program
means.** Every behaviour is decided by syntax, or by the run-time kind of a value where the only
alternatives are "valid" and "error". When the checker cannot decide, it says nothing; when it reports an
error, the program would have failed at run time on that path (or, for an untaken branch, would fail if
taken).

This replaces the returns plan's "the inference becomes normative", which is withdrawn with the one-or-array rule
it served.

### 12.2 Static kinds

**Proposed**: replace the single `TY_HANDLE` bit (pov4.cpp:186) with bits per handle kind (object,
texture, pigment, finish, normal, interior, media, material, transform, camera, and the rest, with the
object keyword carried where known). Literal blocks, built-ins and functions with known results give
kinds; classic names stay unknown. Needed for: early errors for misplaced values (4.3), spreads of the
wrong kind (4.5), extension validity (4.7), and manifesting non-objects (5.2).

Blocks without a table (`background`, `sky_sphere`, `fog`, `rainbow`, `default`, `material_map`) get
one (the block-table coverage plan). That is a precondition of the word rule for those blocks. (`skein` also has none; it
leaves the language, section 15.)

### 12.3 Rule by rule

| Rule | Decided by | The checker's part | Depends on inference? |
|---|---|---|---|
| call against word (`power(2)`) | touching `(` | none needed | no |
| word against name at an entry head | the block's table | warns when a binding is passed over | no |
| operand position (OD-11) | the table's operand shapes | none needed | no |
| `word -1` | the sign rule (OD-10) | none needed | no |
| child against error in child-taking blocks | run-time kind: object or array is valid, else error | reports early when the kind is known | no: error or valid only |
| positional value against misplaced handle | run-time kind | reports early | no: error or valid only |
| `pigment { X }`: colour slot or error | run-time kind | reports early | no: error or valid only |
| spread pairing (same kind) | run-time kind | reports early | no: error or valid only |
| function result shape | the body's text (`return` with a value or not) | reports a manifest of a non-object early | no |
| extension on an array | element kinds at run time | reports early when kinds are known | no, with the precise form in 4.7 |
| extension result shape | V's run-time shape (one value or array) | none | **yes, flagged**: see below |

Flagged: `V { entries }` gives one value if V is one value and an array if V is an array. The shape of
the result follows the value at run time, not syntax. It is accepted (**Proposed**) because both cases
mean the same thing (apply to each object in V), it cannot switch between two different meanings, and for
calls the shape of V is itself fixed by the callee's syntax. The owner's wording in D17 ("checked at
parse time through static typing") must be read as "reported at parse time when decidable"; read
literally, a gap in the checker would reject valid scenes.

Two of today's checker behaviours break the principle and must change: a checker error on a valid
program because a name is typed by its first binding (7.4), and the deferred review finding H3 (operand
state after an `if` depends on the branch), which OD-11 removes.

---

## 13. Diagnostics

All errors are `file:line:column: message`, with a fix where one exists. **Decided** (today, spec
:775-777). New or changed messages this design needs (**Proposed** wording):

- `power(2)`: "'power(2)' is a call, and nothing callable is named power; write 'power 2'".
- `if(X)`: "write 'if (X)': statement words need a space before '('".
- a handle placed bare in a block without children: "a texture goes in 'texture { ...T }'".
- `object { Base translate x }`: "a base object is spread: 'object { ...Base translate x }'" (the
  converter and codemod emit this form, so only hand-written code meets it).
- `union { ...Trees }` with an array: "an array adds children bare: 'union { Trees }'".
- a non-object manifested in a function: "a function manifests only objects; 'return' this value".
- manifest and return in one function (OD-8): "this function returns a value, so it cannot also place
  objects (line N)".
- a binding shadowed by a block word: warning "'output' is the camera's word here; the binding at line N
  is not used".

Diagnostics raised by the classic parser on lowered text must point at the `.pov4` or `.inc4` line that
produced the item, through the call chain for items built in functions (the splice report, part 1, ready). Today
they report lowered line numbers against the main scene. **Decided** (the splice report).

An `.inc4` checked alone reports names it inherits from the main scene (the editor-support work); out of scope here.

---

## 14. Classic compatibility and the converter

`.pov4` is not classic syntax with additions: the `#` language is gone, commas are required, operators
are `==`, `&&`, `||` with C precedence (spec :600-605). Until now every classic block body was still
accepted inside blocks. This design makes the following deliberate breaks, each of which the converter
(`tools/language/codemod/convert.mjs`) must handle. **Decided** that the converter emits the new forms,
and the proof is that converted classic scenes lower to the same scene as the originals (D6).

| Classic | `.pov4` | What the converter emits |
|---|---|---|
| `object { Base translate x }` (base slot) | `object { ...Base translate x }` | the spread form (D14) |
| `texture { T finish { } }`, likewise pigment, normal, finish, interior, media, material, transform, camera | `texture { ...T finish { } }` | the spread form, when T is a value of that kind (OD-2) |
| `pigment { X }` with X a colour | unchanged | unchanged |
| `union { U translate x }` (a CSG's base slot) | `union { ...U translate x }` if U is that CSG kind, else `object { ...U translate x }` | as stated; classic retypes silently (4.5) |
| `light_source { Lamp translate y }` | `light_source { ...Lamp translate y }` | the spread form |
| `sphere { 0, 1 T }` | not valid classic either | nothing to do |
| a classic macro emitting items into a block | `...M(x)` | `...M(x)` (D6); a macro emitting modifiers stays a classic macro, see below |
| `M (x)`, a call with a space | `M(x)` | the touching form (D12) |
| `scale(2)`, a word with a touching operand | `scale (2)` or `scale 2` | spaced (one distribution site) |
| `x -y` meaning subtraction | `x - y` | spaced binary operators (OD-10) |
| `C ? A : B` written without spaces | spaced | spaced (OD-7) |
| `#declare X` inside a macro | hoisted `let X;` plus `X = E;` | no more `global` (7.2) |
| a macro returning objects | a manifesting `fn` (array) | `fn`; call sites in child-taking blocks stay bare |
| a macro returning a value | a returning `fn` | `return E;` |

Kinds in the converter. tree-sitter-pov does not know whether `pigment { X }` holds a colour or a
pigment, or whether `object { A }`'s A is a union. **Proposed**: the converter learns kinds from the
classic declarations it can see (`#declare X = pigment { }`), and for names from classic includes it
asks the renderer, which can report each identifier's kind after a classic parse. The parked entry branch
instead re-ran the renderer with warnings on and rewrote each named site (`--warnings LOG`); either works,
and the second is already written.

Macros that emit modifiers (`texture { } translate x` spliced into an object) cannot become `fn`s, since
functions manifest only objects. **Proposed**: the converter leaves such a macro classic, in a generated
`.inc` beside the converted file, and calls it with `...M(x)`; the classic macro's tokens are spliced as
today (CallEmit, pov4.cpp:4214-4240).

Already in the converter and unchanged: the rewrite table at spec :818-843 and the refusals at :857-870.

The in-place updater for existing `.pov4` files (`tools/language/codemod/pov4.mjs`) carries each stage's
mechanical rewrites (section 20).

---

## 15. Skein

**Decided** (D21): skein leaves the language for now. The owner plans to remove it from
`performance` and park it on an alpha branch, so that everything else can land on master.
It is not part of this design or its implementation order. If skein returns, its expression words take
the `sk_` prefix (D18), in classic syntax as well, because its block-form words (`extrude {`,
`sin {`, `map {`) collide with the language's built-ins and with extension syntax; which words get the
prefix is to be settled then.

---

## 16. History: which earlier decisions are superseded

The owner's decisions in the design discussion, all dated 2026-12-07, in order; entry N is DN. Later ones supersede earlier ones where they conflict.

1. Adopt the spread rule: splicing a function result or variable into a block needs `...`; a bare word
   followed by a bracketed expression is the named item. **Stands**, refined by 12 and 13.
2. Spreading a scalar is an error; spreading one object splices its contents "where compatible"; arrays
   and function results spread their items. **Partly superseded**: scalar error stands; "where
   compatible" is replaced by the same-kind rule (4.5); "function results spread their items" now means
   arrays only, since functions return arrays (15).
3. Replace the per-word workarounds with one shared word rule. **Stands** (4.2).
4. Strict rule: item lists hold only named items and spreads; a bare name or call is "Unknown property".
   **Superseded** by 14: bare names and calls are children in child-taking blocks, positional values in
   blocks with slots.
5. Adopt `Value { items }` and retire the base slot; the first deliberate break. **Stands**, with the base
   slot replaced by `...` (14).
6. The converter emits the new forms; converted scenes lower to the same scene. **Stands** (14).
7. CSG children are not a base slot and not a spread; `...U` on a union splices its children "if that
   falls out cleanly". **Partly superseded** by 14: bare children stand; `...U` splices U's properties,
   and whether children come along is OD-1.
8. Model: entries are properties, children or spreads; textures attach as `texture Mat(c)`.
   **Superseded** by 11 and 14.
9. Children use the `object` keyword (`object A`). **Superseded** by 10 and 14.
10. Do not force `object A`. **Stands**.
11. Reject `texture T` as well. **Stands**; OD-2 recommends `texture { ...T }` instead.
12. Touching brackets. **Stands** (2.3).
13. A word's operand must not touch it. **Stands** (2.4).
14. Splicing properties always needs `...`, base included; bare names and calls only in child-taking
    blocks and at the top level; `...X` on an array there is an error; anything that looks like a call
    is a call. **Stands**: the core.
15. Manifesting functions always return arrays; one item via `return`; a lambda returns one value unless
    its body is an array literal; fragments retired. **Stands** (5).
16. Statement words need a space before `(`; ternary spacing open. **Stands** (2.4, OD-7).
17. Extension on call results; arrays per element, valid for every element; manifesting scalars not
    allowed. **Stands**, with the precise reading in 4.7 and 12.3.
18. Skein words start `sk_`. **Stands**, for when skein returns (15).
19. Casing not strict; extension on any defined value; house style. **Stands** (2.7, 2.8).
20. The JSX-style rule: a bare name followed by `{` is an extension only if it starts uppercase; a
    lowercase word followed by `{` is always the language's block. **Stands** (2.8).
21. Skein leaves the language for now, parked on an alpha branch. **Stands** (15).

From tickets:

- The returns plan (2026-10-11): fragments retired, loops always arrays: **stands**. "Every non-assignment
  statement is a return value", "branches one-or-array", typed tuples and "the inference becomes
  normative": **superseded** by D15 and section 12.1. Destructuring: kept as a later item (5.6).
- The splice report, part 2: "a bare call in item position is a plain value; a result of several items is an error
  with a fix-it": **superseded** by D14 and D15 (bare arrays add children in child-taking blocks;
  elsewhere a bare array is an error). "Where a function only ever returns a single object, an array
  spread of it is a static error": **superseded** by D14 (a spread of one object splices its
  properties). `[F()]` is one element: **stands**.
- The texture-splice report: `...` of a single texture fails. **Resolved** by the same-kind spread (4.5).
- The original language plan "Drop `global`" (2026-10-10): **stands**, now to be carried out (7.2).
- The parked spread branch's "spreading one object into a CSG's children is an error": **superseded** by
  D14.

---

## 17. The five contradictions, settled

1. **The returns plan against the design discussion and the splice report on what a function returns.** Settled by D15: a manifesting
   function always returns an array, `return` gives one value, fragments are retired. The returns plan's
   one-or-array branches and normative inference are withdrawn; its loop rule and fragment retirement
   agree and stand.
2. **Spreading a single object.** Settled by D14: `...X` on one object splices its properties.
   The splice report's sentence calling it a static error is superseded.
3. **`...U` on a union inside a CSG.** Settled by D14: it splices U's properties; the parked branch's
   error is superseded. Whether U's children come along, and whether more children may follow, is OD-1.
4. **`global`.** Settled in favour of the original language plan's decision to drop it, which was never carried out. All 72
   corpus uses have mechanical replacements (7.2). If the owner now prefers to keep `global`, say so
   before stage 6.
5. **Documentation inconsistencies.**
   - `tools/language/reference/SKILL.md:117` says the program cannot query the scene;
     doc/scene-language-4.md:767-771 says `trace`, `inside` and `min_extent` results are read back. Both
     are true in part: a program can query an object value it holds (through a classic round trip), and
     cannot query the scene as a whole except through `tagged { }`. SKILL.md should say exactly that.
   - doc/render-tags.md:212 says the tag keywords need `#version 4.0`; AGENTS.md:19 says a new keyword
     works at every version. The code gates `tags`, `any`, `none` and the filter-tag words on version 4.0
     (parser_tokenizer.cpp:289-302), so render-tags.md is right and AGENTS.md needs a stated exception
     for words that old scenes plausibly use as names. For `.pov4` the question does not arise: it is
     always 4.0.

---

## 18. Map of every open issue

Each item of the open-issues review of 2026-12-07 (a working note kept outside this repository), by its
section there.

| Open-issues item | Where addressed |
|---|---|
| §0.1 the returns plan against the design discussion and the splice report | 17.1, 5.2 |
| §0.2 spreading a single object | 17.2, 4.5 |
| §0.3 `...U` on a union | 17.3, 4.6, OD-1 |
| §0.4 `global` | 17.4, 7.2 |
| §0.5 doc inconsistencies | 17.5 |
| §1 attachment syntax | 4.3, 4.4, 4.5, OD-2, OD-3 |
| §1 `Value { items }` and retiring the base slot | 4.5, 4.7, 14 |
| §1 `tagged { }` against extension of a value named tagged | 4.8, 2.8 |
| §1 exceptions kept on the entry branch (`pigment { P }`, effect calls) | 4.3 (`pigment { P }` becomes `pigment { ...P }`; colours stay bare), 4.8 (effect calls) |
| §1 bare children reintroduce `foo (1+1)` | 2.3, 2.7: touching brackets close it |
| §1 wrappers used only to place a value (`object { X }`, 68 lines) | 4.4: write X bare in child-taking blocks; `X { … }` to modify |
| §1 CSG type is not a value; one-part CSG warning; no null object | Out of scope: a CSG kind as a value needs native construction; null already adds nothing (4.4), which removes the `sphere { 0, 0 }` dummy |
| §1 pure grouping construct (the grouping plan) | Out of scope: its own design; bare arrays in child-taking blocks (4.4) cover the flattening half in the language |
| §1 repeated block items (the repeat-rule plan) | 4.2, stage 2 |
| §1 juxtaposition hazards | 2.3, 2.5, OD-10 |
| §2 explicit spread rule; warn or error for implicit splices | 4.5; implicit splices are gone (5.4), so neither |
| §2 the texture-splice report | 4.5 |
| §2 the splice report, part 2 | 16, 5.4 |
| §2 modifier lists as values | 4.8, 5.5, OD-12 |
| §2 fragment edge cases from review 1 | Moot: fragments are retired; `...T` parameters take arrays, dictionaries or handles by place (4.5) |
| §2 quadratic appends | 6: out of scope |
| §3 one rule for a block's words | 4.2 |
| §3 bare `output` in a camera | 4.8 |
| §3 `resolution (1+1)` | 2.3 (it is no longer a call) |
| §3 `tagged` heads an item only before `{` | 2.8, 4.8 |
| §3 mode words clear operand state | 4.2, OD-11 |
| §3 `inherit` only in `tags`; `to` in portals | 4.2 (block-scoped words); unchanged |
| §3 the mode-words plan: mode words as values | 4.2: out of scope, shadowing half answered |
| §4 inference becomes normative | 12.1: withdrawn |
| §4 checker types a name by its first binding | 7.4, 12.3 |
| §4 checker and runtime disagree (H3, M3, dead branches, classic names) | 12.3; H3 removed by OD-11; the rest stay checker-only misses, acceptable under 12.1 |
| §4 sharp edges (unpinned parameters, colours in map entries, sub-vectors) | Out of scope: unchanged expression typing |
| §4 colour `==` | 3.3 |
| §4 integer and bit operators | 2.1 (bitwise built-ins exist; shifts and hex out of scope) |
| §4 records, tuples, references | 5.6 (destructuring later); references out of scope |
| §5 the render-time lambdas plan | 9 |
| §5 the returns plan | 5, 16 |
| §5 pipes (the pigment-pipeline plan, the expression-pipeline plan) | 5.6: out of scope |
| §5 `trace` output parameter | 9 |
| §5 classic macro features with no 4.0 form | 14: refusals unchanged |
| §5 classic macros inside blocks run late | 11: a consequence of lowering, unchanged |
| §5 verbose default lambdas, `Opts["each"](…)` | Out of scope: style |
| §6 `global` | 7.2 |
| §6 inputs: supplied or not, classic knobs, structured, metadata, `.inc4` inputs | 7.3 (`.inc4` inputs kept); the rest out of scope |
| §6 scope rules | 7.1 |
| §7 the truthiness change | 3.3 |
| §7 has-key and get-with-default; dictionary merge | 6 (`has`, `get`); 4.8 (merge by spread already works) |
| §7 string interpolation, assert | 6: out of scope |
| §8 modules | 8: out of scope |
| §8 `#version` leak | 8: out of scope |
| §8 classic cannot include 4.0 | 8: unchanged |
| §8 file I/O, bulk data, computed include names | Out of scope |
| §9 the light-receivers plan, reading tags, the look_at plan | 10: out of scope |
| §10 the native-construction plan: native execution | 11 |
| §10 query built-ins' cost | 11: unchanged |
| §11 converter must emit new forms | 14 |
| §11 deliberate breaks | 14 |
| §11 layered textures in the converter | 5.4 |
| §11 refusal list, spike findings, the distribution port, the migration notes, a scene port | 14: unchanged; distribution porting continues against this design |
| §12 the splice report, part 1 | 13 |
| §12 the block-table coverage plan | 12.2, 15, stage 2 |
| §12 new messages only on unmerged branches | 13 |
| §12 editor checks of includes (the editor-support work) | 13: out of scope |
| §13 defaults, refraction syntax, tooling tickets, snoozed explorations | Out of scope: not language design |
| Skein word collisions (new, D18, D21) | 15: skein leaves the language |

---

## 19. The parked branches

Both fork branches are single commits on `ba9bddd82`, unpushed, and conflict with each other in
`pov4.cpp`.

**Fork `feature/pov4-spread-rule` (`b7ff248bd`)**, 8 files, +701/-301. Salvage:

- the shared word rule (`ContextualItem`, `SplitHead`, `AwaitsNext`) and the removal of the photon
  lowering and the `output` special case: the basis of stage 2, though "a bound name right after a keyword
  is its value" is replaced by operand shapes (OD-11);
- the spread of a single value as its properties (fixing the bug of the texture-splice report), and the scalar-spread error: the basis
  of stage 5's spread;
- the fixes from the branch's two review rounds that are about words, the checker and
  performance (operand state, typo checks on included names, per-node source copies, memoised tables);
- `tests/pov4/spread.sh`, rewritten to the final rules.

Redo: the implicit-splice warnings (`PutBare`, `ItemRule`): implicit splices are gone, not warned about;
the "one object into a CSG is an error" rule (superseded); everything that assumes fragments, including
"a fragment holding one array spreads its elements" (review finding M1b).

**Fork `wip/pov4-entry-model` (`beb686c7e`)**, 35 files, no worktree. Salvage:

- the `extension` grammar rule (name, call, member or index followed by `{`), which matches D19;
  add the uppercase check of 2.8;
- `VALUE_BLOCKS` and `Pov4TakesValues` in `blocks.mjs` and `pov4schema.h` (the positional-slot blocks of
  4.3);
- the `--in-place` and `--warnings LOG` machinery in `tools/language/codemod/pov4.mjs`, and the
  converter's base-slot rewrite, retargeted from `object Base { }` to `object { ...Base }`;
- the "Entries, values and spreads" spec section's structure and its "deliberate break" table.

Redo: `object A`, `texture T` and the other keyword-plus-value forms (rejected, D10 and D11); the
"Unknown property" rule for bare names (superseded by D14); `POV4_ITEM_RULES=warn` as a mode (each
stage lands its rules as errors with the codemod run in the same change); the rewritten fixtures; the
regenerated `parser.c`.

**The private corpus's `wip/pov4-entry-model` branch**, 22 files, +185/-194: codemod output in the
rejected forms. Redo it by running the final codemod; do not rebase it. It also shows rewrites that look
wrong under any model (`pigment { Pig }` became `Pig { }`, `normal { Base }` became `Base { }`, in one library), which the stage 5 codemod must not repeat. Its branch for the spread rule has no
commits.

---

## 20. Implementation order

Each stage is independently landable (as its own pull request, or as commits of one branch landed
together, as the owner prefers), carries its codemod run over both corpora in the same change, and passes
three gates:

- **Twins**: `tests/pov4/identical.sh` (the 18 twin fixtures render identically as classic, `.pov4` and
  lowered text, plus the `+ML3.7` and expected-failure cases), with fixtures updated to the stage's syntax
  and new `err_*` cases for each new error.
- **Corpora**: every `.pov4` and `.inc4` scene in the fork (77 files) and the private corpus (47 files), after the stage's codemod, lowers (`+GL`) to the same classic text as before the stage, or,
  where the text legitimately changes form, renders pixel-identical. The 20 private-corpus files that
  do not run on `performance` (generated bake includes, removed `subsurface { spacing }`, an outer scene;
  measured during the design discussion) are checked statically only.
- **Converter proof**: `tools/language/eval/eval.mjs` over `distribution/scenes` shows no new A against B
  difference (classic against the converted scene at the classic version).

Stages:

1. **Lexical rules.** Touching `(` for calls (`token.immediate` in `arguments`), touching parameter
   lists, a space after statement words, spaces around the ternary (OD-7), and the sign rule (OD-10, an
   external-scanner token). With the sign rule, remove the evaluator's `word -1` split. Codemod: nothing to change in the
   corpora by census, so the gate is a no-op check plus tree-sitter corpus tests.
2. **Words.** The shared word rule (salvaged), operand shapes and repeat cardinality in the language
   definition (OD-11, the repeat-rule plan), positional-slot blocks (salvaged `VALUE_BLOCKS`), the remaining block
   tables (the block-table coverage plan). Remove the photon, `output`, `tagged`, `mix`, `light_samples` and `refraction off`
   special cases. Codemod: the two statement-as-operand sites.
3. **Static kinds.** Split `TY_HANDLE` into kinds; checker only, no behaviour change. Gate addition: the
   checker raises no new error on any corpus scene that runs.
4. **Function shapes.** Retire fragments; manifesting functions return arrays of objects; returning
   functions; braced lambdas (OD-9); `[F()]` holds the array; OD-8. Codemod: add `return` to
   scalar-returning bodies; rewrite modifier-returning functions to object-to-object functions (OD-12),
   by hand where the codemod cannot (about 15 functions, listed by a census run first). Converter: macro
   to `fn` by shape; modifier macros stay classic.
5. **Entries.** The same-kind spread (OD-2, OD-5), bare children in child-taking blocks, positional
   values, the base slot retired in favour of `...`, extension syntax with the uppercase rule (2.8) and
   per-element application, OD-1's error for children after a spread, the diagnostics of section 13.
   Converter: the base-slot and attachment rewrites of section 14, with kinds from the renderer. Codemod:
   the corpora's base slots and attachments (a first pattern search finds about 170 candidate lines,
   some of them positional values that only the parser can tell apart).
6. **Drop `global`.** Evaluator, grammar, converter hoisting, codemod (72 sites).
7. **Built-ins and polish.** `reduce`, `has`, `get` (OD-6); truthiness (the truthiness change); lowered-text line
   mapping (the splice report, part 1).

After these, separately scheduled: render-time lambdas (the native function compiler then the render-time lambdas plan), native construction
(the native-construction plan, which unblocks OD-1's second half), destructuring, and the later items marked out of scope.

Stages 1, 2, 3, 6 and 7 do not depend on each other's code and may land in any order. Stage 5 needs
stage 4 (bare calls returning arrays add children) and is easier after stage 3 (early errors), though not
blocked by it.
