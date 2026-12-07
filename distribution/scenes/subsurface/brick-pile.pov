// Brick pile: small translucent bricks under a sky panel and a low warm sun, declared as one scattering field so light
// entering one brick travels on into its neighbours. Units are millimetres. The field is parsed; its transport is to come.
#version 4.0;
#ifndef (Field) #declare Field=1; #end           // 0 leaves the field out
#ifndef (Reach) #declare Reach=1; #end           // the field's reach_scale: 1 is physical, larger carries further
#ifndef (Seed) #declare Seed=3; #end             // which bricks are missing

global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }
background { rgb <0.02, 0.025, 0.035> }
camera { location <-70, 120, -420> look_at <0, 45, 20> angle 30 }
// a soft panel overhead and a low warm sun behind the camera's left shoulder
light_source { <0, 400, 0> rgb 0.6 area_light <300, 0, 0>, <0, 0, 300>, 4, 4 adaptive 1 jitter }
light_source { <-900, 160, -700> rgb <1.4, 1.1, 0.75> }

#declare Abs=texture { pigment { rgb <0.85, 0.82, 0.7> } finish { diffuse 0.8 specular 0.2 roughness 0.02 subsurface { translucency 0.4 } } }
#declare Brick=difference {
    box { <0, 0, 0>, <15.8, 9.6, 15.8> }
    box { <1.2, -1, 1.2>, <14.6, 8.6, 14.6> }
}
#if (Field)
  scattering_field { "pile" domain { box { <-100, -1, -1>, <100, 100, 50> } } model diffusion reach_scale Reach }
#end
#declare R=seed(Seed);
union {
    #for (Y, 0, 9)
        #for (X, 0, 11 - (Y > 6 ? 2 : 0))
            #for (Z, 0, 2)
                #if (rand(R) > 0.12)
                    object { Brick translate <X * 16 - 96 + mod(Y, 2) * 8, Y * 9.6, Z * 16> }
                #end
            #end
        #end
    #end
    texture { Abs }
    interior { ior 1.5 }
}
plane { y, 0 pigment { rgb 0.35 } }
