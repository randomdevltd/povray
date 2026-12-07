#!/bin/sh
# scattering_field.sh <povray> <srcdir>: the block parses in both languages, each malformed one stops with its own message,
# its words stay free as names, Filter_Tags removes a tagged field, and a scene renders the same with or without it.
set -eu
POVRAY=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
SRCDIR=$(cd "$2" && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
fail() { echo "scattering_field: $1" >&2; exit 1; }
run() { file=$1; shift; "$POVRAY" +i"$file" +w1 +h1 +wt1 -f -d -p -v -gp "$@" >"$file.log" 2>&1; }
flat() { tr '\n' ' ' <"$1.log" | tr -s '[:space:]' ' '; }
write() {
    { if [ "$2" = pov ]; then echo '#version 3.8;'; fi
      echo 'global_settings { assumed_gamma 1 }'
      printf '%s\n' "$3"
    } >"$1.$2"
}
# rejects <name> <message fragment> <scene text> [4.0 fragment]: both languages stop the parse with the message; the
# 4.0 checker may name an unknown word first
rejects() {
    for language in pov pov4; do
        write "$1" "$language" "$3"
        if run "$1.$language"; then cat "$1.$language.log"; fail "$1 in $language parsed"; fi
        expected=$2; [ "$language" = pov4 ] && [ $# -gt 3 ] && expected=$4
        flat "$1.$language" | grep -F "$expected" >/dev/null || { cat "$1.$language.log"; fail "$1 in $language: no '$expected'"; }
    done
}
# accepts <name> <scene text>: both languages parse it
accepts() {
    for language in pov pov4; do
        write "$1" "$language" "$2"
        run "$1.$language" || { cat "$1.$language.log"; fail "$1 in $language failed"; }
    done
}

accepts full 'scattering_field { "pile" domain { box { -2, 2 } } members tagged { "brick" } model diffusion resolution 2 samples 8 reach_scale 1.5 }
scattering_field { domain { sphere { 10, 1 } } model ordinates orders 6 directions 26 cells 20000 }
box { -1, 1 } union { sphere { 0, 0.5 } sphere { 1, 0.2 } scattering_field { member off } }'
flat full.pov | grep -F "does not carry light through it yet" >/dev/null || fail "no warning that the field carries no light yet"
# the field builds its voxel grid after the bounds: a subsurface sphere is its member, a plain box its occluder
accepts built 'scattering_field { "pile" domain { box { -2, 2 } } cells 4096 samples 4 }
sphere { 0, 1 pigment { rgb 0.8 } finish { subsurface { translucency 0.5 } } }
box { <1.2, -0.5, -0.5>, <1.9, 0.5, 0.5> pigment { rgb 0.5 } }'
for language in pov pov4; do
    flat built.$language | grep -F 'Scattering field "pile": 16x16x16 voxels' >/dev/null || { cat built.$language.log; fail "no grid built in $language"; }
    flat built.$language | grep -F '1 members (2 materials), 1 occluders, 0 sources' >/dev/null || { cat built.$language.log; fail "members and occluders miscounted in $language"; }
done

rejects no_domain 'needs a domain' 'scattering_field { model diffusion }'
rejects both_sizes 'resolution or cells, not both' 'scattering_field { domain { box { -2, 2 } } resolution 2 cells 1000 }'
rejects unbounded 'must be a finite solid' 'scattering_field { domain { plane { y, 0 } } }'
rejects orders_diffusion 'belong to model ordinates' 'scattering_field { domain { box { -2, 2 } } model diffusion orders 4 }'
rejects bad_model 'must be diffusion' 'scattering_field { domain { box { -2, 2 } } model bogus }' "Unknown name 'bogus'"
rejects zero_resolution 'must be more than 0' 'scattering_field { domain { box { -2, 2 } } resolution 0 }'
rejects few_orders 'integer from 2 to 64' 'scattering_field { domain { box { -2, 2 } } model ordinates orders 1 }'
rejects repeated "only one 'reach_scale'" 'scattering_field { domain { box { -2, 2 } } reach_scale 1 reach_scale 2 }'
rejects member_in_field "belongs in an object's" 'scattering_field { domain { box { -2, 2 } } member off }'
rejects domain_in_object 'belongs to a top-level' 'sphere { 0, 1 scattering_field { domain { box { -2, 2 } } } }'
rejects empty_object "needs 'member on' or 'member off'" 'sphere { 0, 1 scattering_field { } }'
rejects partial_overlap 'overlaps the one at' 'scattering_field { domain { box { -2, 2 } } }
scattering_field { domain { box { 0, 3 } } }'
rejects flat_domain 'must be a finite solid' 'scattering_field { domain { polygon { 4, <0, 0>, <1, 0>, <1, 1>, <0, 1> } } }'
rejects bare_member 'Parse Error' 'sphere { 0, 1 scattering_field { member } }'
accepts nested 'scattering_field { domain { box { -4, 4 } } }
scattering_field { domain { box { -1, 1 } } }
scattering_field { domain { box { 10, 12 } } }'
# bounds that overlap are not domains that overlap
accepts apart_spheres 'scattering_field { domain { sphere { 0, 1 } } }
scattering_field { domain { sphere { <1.5, 1.5, 0>, 1 } } }'
rejects sphere_crossing 'overlaps the one at' 'scattering_field { domain { sphere { 0, 1 } } }
scattering_field { domain { box { -0.8, 0.8 } } }'

# the field's words stay free as names
write domain_string pov '#declare domain = "a";
scattering_field { domain { box { -2, 2 } } }'
run domain_string.pov || { cat domain_string.pov.log; fail "a string named domain took the domain block as the field's name"; }
write names pov '#declare domain = 1; #declare members = 2; #declare model = 3; #declare resolution = 4;
#declare reach_scale = 5; #declare orders = 6; #declare directions = 7; #declare member = 8;
sphere { 0, domain + members + model + resolution + reach_scale + orders + directions + member }'
run names.pov || { cat names.pov.log; fail "the field's words are not free as names in the classic language"; }
write names pov4 'let domain = 1; let members = 2; let model = 3; let resolution = 4; let reach_scale = 5;
let orders = 6; let directions = 7; let member = 8;
sphere { 0, domain + members + model + resolution + reach_scale + orders + directions + member }'
run names.pov4 || { cat names.pov4.log; fail "the field's words are not free as names in 4.0"; }

# Filter_Tags removes a field by its tags: no warning, and no overlap check against a removed field
write tagged pov4 'scattering_field { domain { box { -2, 2 } } tags { "glow" } }
scattering_field { domain { box { 0, 3 } } tags { "other" } }'
run tagged.pov4 Filter_Tags='"other"' || { cat tagged.pov4.log; fail "a field removed by Filter_Tags still took part"; }
flat tagged.pov4 | grep -F "does not carry light through it yet" >/dev/null || fail "the field Filter_Tags keeps was dropped too"
run tagged.pov4 Filter_Tags='"none_of_them"' || { cat tagged.pov4.log; fail "filtering out every field failed"; }
if flat tagged.pov4 | grep -F "does not carry light through it yet" >/dev/null; then fail "a field Filter_Tags rejects was kept"; fi

# until the field carries light, a scene renders the same with it as without it
for field in 0 1; do
    "$POVRAY" +i"$SRCDIR/tests/render/scattering_field.pov" +w48 +h36 -a -d -p -v -gp +fp16 Declare=Field=$field \
        +o"field$field.ppm" >"field$field.log" 2>&1 || { cat "field$field.log"; fail "render with Field=$field failed"; }
done
for field in 0 1; do tail -c $(( 6 * 48 * 36 )) "field$field.ppm" >"field$field.pixels"; done
cmp -s field0.pixels field1.pixels || fail "the scene renders differently with the field declared"
echo "scattering_field: ok"
