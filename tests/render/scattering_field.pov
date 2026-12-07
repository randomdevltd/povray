// scattering_field.pov: a small pile of translucent bricks declared as one scattering field, and a pebble kept out.
// Field=0 leaves the field out, Field=1 carries light between the bricks, Field=2 is a field with no member in it.
#version 3.8;
#ifndef (Field) #declare Field = 1; #end
global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }
camera { location <0, 30, -80> look_at <0, 8, 0> angle 30 }
light_source { <-200, 300, -200> rgb 1 }
#declare Flesh = texture { pigment { rgb <0.9, 0.85, 0.7> } finish { diffuse 0.8 subsurface { translucency 0.5 } } }
#if (Field = 1)
  scattering_field { "pile" domain { box { <-40, -1, -20>, <40, 30, 20> } } model diffusion resolution 4 reach_scale 1 }
#end
#if (Field = 2)
  scattering_field { "empty" domain { box { <100, -1, -20>, <180, 30, 20> } } model diffusion resolution 4 }
#end
#for (X, 0, 3)
  #for (Y, 0, 1)
    box { <X * 16 - 32, Y * 10, -8>, <X * 16 - 16.4, Y * 10 + 9.6, 8> texture { Flesh } interior { ior 1.5 } }
  #end
#end
sphere { <0, 24, 0>, 3 texture { Flesh } interior { ior 1.5 } #if (Field) scattering_field { member off } #end }
plane { y, 0 pigment { rgb 0.5 } }
