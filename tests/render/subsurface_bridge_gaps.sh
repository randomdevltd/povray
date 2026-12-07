#!/bin/sh
# subsurface_bridge_gaps.sh <povray> <srcdir>: an object's subsurface { bridge_gaps } parses in both languages (a width in
# millimetres, on, off), rejects a negative or non-finite width, keeps on as the word in a .pov4 scene, and leaves the word
# free as an identifier.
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
    for value in -0.1 -1; do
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
echo 'subsurface_bridge_gaps: ok'
