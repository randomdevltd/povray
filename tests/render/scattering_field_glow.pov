// scattering_field_glow.pov: a running-bond pile of hollow translucent bricks with a light buried in it, and a shell
// of the same bricks around an opaque core, under panels above and below and a low warm sun. Units are mm.
// Field=0 is per-brick subsurface alone; Field=1 declares one scattering_field per subject, carrying light between bricks.
#version 3.8;
#ifndef (Field) #declare Field = 1; #end
#ifndef (Buried) #declare Buried = 1; #end
#ifndef (Sun) #declare Sun = 1; #end
#ifndef (Panels) #declare Panels = 1; #end
#ifndef (Translucency) #declare Translucency = 1.0; #end
#ifndef (Resolution) #declare Resolution = 4; #end
global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }
camera { location <-35, 170, -275> look_at <98, 20, 45> angle 44 }
background { rgb <0.010, 0.012, 0.020> }

#declare Flesh = material {
  texture { pigment { rgb <0.92, 0.90, 0.86> } finish { diffuse 0.9 specular 0.3 roughness 0.01 subsurface { translucency Translucency } } }
  interior { ior 1.5 }
}
#declare Pitch = 16; #declare Course = 9.6;
#macro Brick(P)
  union {
    difference { box { P, P + <15.8, 9.6, 15.8> } box { P + <1.2, -0.1, 1.2>, P + <14.6, 8.6, 14.6> } }
    #for (I, 0, 1) #for (J, 0, 1)
      cylinder { P + <3.9 + 8 * I, 9.6, 3.9 + 8 * J>, P + <3.9 + 8 * I, 11.3, 3.9 + 8 * J>, 2.4 }
    #end #end
    material { Flesh }
  }
#end

// the pile: 8 x 6 x 6 bricks, each course shifted half a brick; the brick at (3, 3, 3) holds the buried light
#declare PileAt = <-20, 0, 0>;
#declare Buried_P = PileAt + <3 * Pitch + 0.5 * Pitch, 3 * Course, 3 * Pitch + 0.5 * Pitch>;
#for (Y, 0, 5)
  #declare Off = mod(Y, 2) * 0.5 * Pitch;
  #for (X, 0, 7) #for (Z, 0, 5)
    Brick(PileAt + <X * Pitch + Off, Y * Course, Z * Pitch + Off>)
  #end #end
#end
#if (Buried)
  sphere { Buried_P + <7.9, 4.2, 7.9>, 1.5
    pigment { rgb <1, 0.55, 0.25> } finish { ambient 0 emission 1 diffuse 0 }
    light { pigment { rgb <1, 0.55, 0.25> } brightness 250 nits samples 16 }
  }
#end

// the shell: one brick thick, 6 x 5 x 5, around an opaque core
#declare ShellAt = <130, 0, 10>;
#for (Y, 0, 4) #for (X, 0, 5) #for (Z, 0, 4)
  #if (X = 0 | X = 5 | Y = 0 | Y = 4 | Z = 0 | Z = 4)
    Brick(ShellAt + <X * Pitch, Y * Course, Z * Pitch>)
  #end
#end #end #end
box { ShellAt + <Pitch, Course, Pitch>, ShellAt + <5 * Pitch - 0.2, 4 * Course - 0.1, 4 * Pitch - 0.2>
  pigment { rgb 0.6 } finish { diffuse 0.8 }
}

#if (Panels)
  box { <-300, 420, -300>, <500, 422, 400> no_image
    pigment { rgb 1 } finish { ambient 0 emission 1 diffuse 0 }
    light { brightness 0.35 nits samples 16 }
  }
  box { <-300, -122, -300>, <500, -120, 400> no_image
    pigment { rgb 1 } finish { ambient 0 emission 1 diffuse 0 }
    light { brightness 0.12 nits samples 16 }
  }
#end
#if (Sun)
  light_source { <-2600, 420, -900> rgb <1.0, 0.80, 0.55> * 1.1 parallel point_at <0, 0, 0> }
#end

#if (Field)
  scattering_field { "pile" domain { box { PileAt + <-1, -1, -1>, PileAt + <8.5 * Pitch + 1, 6 * Course + 3, 6.5 * Pitch + 1> } }
    resolution Resolution }
  scattering_field { "shell" domain { box { ShellAt + <-1, -1, -1>, ShellAt + <6 * Pitch + 1, 5 * Course + 3, 5 * Pitch + 1> } }
    resolution Resolution }
#end
