#!/bin/sh
# subsurface_bridge_gaps.sh <povray> <srcdir>: an object's subsurface { bridge_gaps } parses in both languages (a width in
# millimetres, on, off), rejects a negative or non-finite width, keeps on as the word in a .pov4 scene, and leaves the word
# free as an identifier. On a wall of bricks with 0.2 mm air gaps (tests/render/subsurface_bridge_gaps.pov) it changes
# nothing when absent, 0 or off; bridging the gaps drops their walls from the map and lights the wall about as the same
# bricks overlapping do, a buried light's paths among them included; a bridge narrower than two parts' gap leaves them as
# they were, and a wider one joins them.
set -eu
POVRAY=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
SRCDIR=$(cd "$2" && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
fail() { [ -f "$name.log" ] && cat "$name.log"; echo "subsurface_bridge_gaps: $*"; exit 1; }
write() {
    { if [ "$2" = pov ]; then echo '#version 3.7;'; else echo '// 4.0'; fi
      echo 'global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }'
      echo 'camera { location <0, 0, -6> look_at 0 }'
      echo 'light_source { <-5, 5, -5>, rgb 1 }'
      printf 'sphere { 0, 1 pigment { rgb 0.9 } finish { subsurface { translucency 0.5 } } subsurface { domain_cells 200 bridge_gaps %s } }\n' "$3"
    } >"$1.$2"
}
for language in pov pov4; do
    for value in 0.25 0 on off 1e-3; do
        name=accept_${language}_$value
        write "$name" "$language" "$value"
        "$POVRAY" +i"$name.$language" +w8 +h8 +wt1 +pr -a -f -d -p +GL"$name.lowered" >"$name.log" 2>&1 || fail "bridge_gaps $value was refused in $language"
    done
    for value in -0.1 -1 1e400; do
        name=reject_${language}_$value
        write "$name" "$language" "$value"
        if "$POVRAY" +i"$name.$language" +w8 +h8 +wt1 +pr -a -f -d -p >"$name.log" 2>&1; then fail "bridge_gaps $value was accepted in $language"; fi
        tr '\n' ' ' <"$name.log" | tr -s '[:space:]' ' ' | grep -F "bridge_gaps must be on, off, or a finite gap width of 0 or more millimetres." >/dev/null ||
            fail "bridge_gaps $value failed for another reason in $language"
    done
done
# a .pov4 scene lowers on and off after bridge_gaps as the words, not the 1 and 0 they evaluate to elsewhere
for value in on off; do
    name=accept_pov4_$value
    grep -q "bridge_gaps $value" "$name.lowered" || fail "the .pov4 scene lowered bridge_gaps $value as $(grep -o 'bridge_gaps [^ }]*' "$name.lowered")"
done
# the word stays free as an identifier
name=identifier
cat >identifier.pov <<'SCENE'
#version 3.7;
#declare bridge_gaps = 0.25;
global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }
camera { location <0, 0, -6> look_at 0 }
light_source { <-5, 5, -5>, rgb 1 }
sphere { 0, 1 pigment { rgb 0.9 } finish { subsurface { translucency 0.5 } } subsurface { bridge_gaps bridge_gaps } }
SCENE
"$POVRAY" +iidentifier.pov +w8 +h8 +wt1 +pr -a -f -d -p >identifier.log 2>&1 || fail 'bridge_gaps was not free as an identifier'

# renders of the wall: 16-bit PPM, the log's dropped walls and the body's area
scene=$SRCDIR/tests/render/subsurface_bridge_gaps.pov
W=160; H=100
render() {
    name=$1; shift
    "$POVRAY" +i"$scene" +w$W +h$H +wt2 +pr -a -d -p -v -gp +fp16 File_Gamma=1 +o"$name.ppm" "$@" >"$name.log" 2>&1 || fail "the $name render failed"
    tr '\n' ' ' <"$name.log" | tr -s '[:space:]' ' ' >"$name.flat"
    walls=$(grep -o 'on walls of bridged gaps [0-9]*' "$name.flat" | grep -o '[0-9]*$')
    area=$(grep -o 'Method 2 on the union at <16, [^)]*): area [^,]*' "$name.flat" | sed 's/.*area //')
    echo "$walls $area" >"$name.each"
}
# whether two renders' pixels are the same (the header carries the render date)
same() { [ "$(tail -c $(( 6 * W * H )) "$1.ppm" | cksum)" = "$(tail -c $(( 6 * W * H )) "$2.ppm" | cksum)" ]; }
# mean absolute difference of two renders, per channel on 0 to 1
difference() {
    for f in "$1" "$2"; do tail -c $(( 6 * W * H )) "$f.ppm" | od -An -v -tu2 --endian=big -w2; done |
        awk -v n=$(( 3 * W * H )) 'NR <= n { a[NR] = $1; next } { d = a[NR - n] - $1; s += (d < 0) ? -d : d } END { printf "%.6f", s / n / 65535 }'
}
render absent
render zero Declare=Bridge=0
render off Declare=Bridge=-3
same absent zero || { name=zero; fail 'bridge_gaps 0 changed the image'; }
same absent off || { name=off; fail 'bridge_gaps off changed the image'; }
render overlap Declare=Joint=1
render bridged Declare=Bridge=0.25
render on Declare=Bridge=-2
read walls area <absent.each; [ "$walls" = 0 ] || { name=absent; fail "walls were dropped with no bridge_gaps: $walls"; }
gapArea=$area
read walls overArea <overlap.each
read walls area <bridged.each
bridgedArea=$area
[ "$walls" -gt 0 ] || { name=bridged; fail 'bridge_gaps 0.25 dropped no gap walls'; }
# the gapped wall's area counts its gap walls; bridged, it is the outer faces, about the overlapping wall's (a few % less: the
# gapped bricks are 0.3 mm smaller each way)
awk -v g="$gapArea" -v b="$area" -v o="$overArea" 'BEGIN { exit !(b < 0.75 * g && b > 0.85 * o && b < 1.02 * o) }' ||
    { name=bridged; fail "the bridged area $area is not the outer faces' (gapped $gapArea, overlapping $overArea)"; }
read walls area <on.each
[ "$walls" -gt 0 ] || { name=on; fail 'bridge_gaps on dropped no gap walls of 0.2 mm in a material that diffuses farther'; }
# on is the material's longest diffusion length, which the log gives: a 0.9 white at translucency 0.5 mm diffuses about
# 11.6 mm, not the 1 mm the word evaluates to elsewhere; 0.25 is reported as itself
width=$(grep -o 'bridging air gaps up to [0-9.e+-]* mm' on.flat | head -1 | sed 's/.* to \([^ ]*\) mm/\1/')
awk -v w="$width" 'BEGIN { exit !(w > 8 && w < 16) }' || { name=on; fail "bridge_gaps on bridged up to '$width' mm, not the material's diffusion length"; }
grep -q 'bridging air gaps up to 0.25 mm' bridged.flat || { name=bridged; fail 'bridge_gaps 0.25 was not reported as 0.25 mm'; }
gapped=$(difference absent overlap); bridged=$(difference bridged overlap)
echo "subsurface_bridge_gaps: off the overlapping wall by $gapped gapped, $bridged bridged; area $gapArea gapped, $bridgedArea bridged, $overArea overlapping"
awk -v g="$gapped" -v b="$bridged" 'BEGIN { exit !(b < 0.5 * g) }' ||
    { name=bridged; fail "bridged is not close to the overlapping wall: $bridged against the gapped wall's $gapped"; }
# mean light one render adds to another, a - b, per channel on 0 to 1
adds() {
    for f in "$1" "$2"; do tail -c $(( 6 * W * H )) "$f.ppm" | od -An -v -tu2 --endian=big -w2; done |
        awk -v n=$(( 3 * W * H )) 'NR <= n { a[NR] = $1; next } { s += a[NR - n] - $1 } END { printf "%.6f", s / n / 65535 }'
}
# a volume light buried in the second brick: its paths cross the bridged gaps, as they cross the overlapping bricks
render buriedGap Declare=Buried=1
render buriedOverlap Declare=Buried=1 Declare=Joint=1
render buriedBridged Declare=Buried=1 Declare=Bridge=0.25
gapped=$(difference buriedGap buriedOverlap); bridged=$(difference buriedBridged buriedOverlap)
echo "subsurface_bridge_gaps: buried light off the overlapping wall by $gapped gapped, $bridged bridged"
# the buried light's own share (each buried render less its unburied one), so the outside lights cannot carry the check:
# held in its brick by the gaps it reaches fewer faces; its total, not its pixels, which the walks' few samples make blotchy
own=$(adds buriedOverlap overlap); gappedOwn=$(adds buriedGap absent); bridgedOwn=$(adds buriedBridged bridged)
echo "subsurface_bridge_gaps: the buried light adds $own on the overlapping wall, $gappedOwn gapped, $bridgedOwn bridged"
awk -v o="$own" -v g="$gappedOwn" -v b="$bridgedOwn" 'BEGIN { d = o - g; e = o - b; exit !(o > 0.005 && d > 0 && (e < 0 ? -e : e) < 0.6 * d) }' ||
    { name=buriedBridged; fail "the buried light's bridged share $bridgedOwn is not near the overlapping $own against the gapped $gappedOwn"; }
awk -v g="$gapped" -v b="$bridged" 'BEGIN { exit !(b < 0.6 * g) }' ||
    { name=buriedBridged; fail "the buried light's bridged wall is not close to the overlapping one: $bridged against $gapped"; }
# two spheres 1 mm apart: a 0.25 mm bridge leaves them as they were, a 2 mm one joins their near faces
render parts Declare=Bricks=0 Declare=Parts=1
render partsNarrow Declare=Bricks=0 Declare=Parts=1 Declare=Bridge=0.25
render partsWide Declare=Bricks=0 Declare=Parts=1 Declare=Bridge=2
same parts partsNarrow || { name=partsNarrow; fail 'a bridge narrower than the parts gap changed them'; }
read walls area <partsWide.each
[ "$walls" -gt 0 ] || { name=partsWide; fail 'a bridge wider than the parts gap left their facing faces'; }
echo 'subsurface_bridge_gaps: ok'
