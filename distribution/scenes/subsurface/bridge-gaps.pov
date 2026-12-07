// Persistence of Vision Ray Tracer Scene Description File
// bridge-gaps.pov: a little wall of snow-white bricks with bevelled edges and 0.2 mm joints, lit by a low warm sun and a
// cool sky. Each brick is a member of one method 2 body (the union). With Bridge = 0 the joints are air: light entering a
// brick diffuses only inside that brick, the walls of the joints are dark surface, and the bricks read grey at their
// edges. With the default Bridge = 0.25 the union's subsurface { bridge_gaps 0.25 } lets the light diffuse across joints
// narrower than 0.25 mm as if they were material, so the wall glows as one block, while the joints still show.
//
//   povray +Ibridge-gaps.pov +W640 +H400 -A
//   povray +Ibridge-gaps.pov +W640 +H400 -A Declare=Bridge=0
//
// Declares: Bridge (mm; 0 off; -1 writes bridge_gaps on, the material's longest diffusion length), Gap (joint, mm),
// Cells (the body's subsurface domain_cells).
#version 3.7;
#ifndef (Bridge) #declare Bridge = 0.25; #end
#ifndef (Gap) #declare Gap = 0.2; #end
#ifndef (Cells) #declare Cells = 40000; #end
global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 samples 4, 2 } }
camera { location <32, 34, -120> look_at <32, 17, 0> right x * image_width / image_height angle 36 }
// a low warm sun from the front left and a dim cool sky above
light_source { <-120, 40, -150>, rgb <1, 0.82, 0.6> * 1.3 }
light_source { <40, 300, -60>, rgb <0.55, 0.65, 0.85> * 0.5 area_light <80, 0, 0>, <0, 0, 80>, 4, 4 adaptive 1 jitter }
background { rgb <0.12, 0.14, 0.2> }
plane { y, 0 pigment { rgb 0.25 } finish { diffuse 0.8 } }
#declare Snow = material {
  texture { pigment { rgb <0.93, 0.95, 1> } finish { ambient 0 diffuse 0.95 specular 0.15 roughness 0.03 subsurface { translucency 0.4 } } }
  interior { ior 1.31 }
}
// a brick 16 x 9.6 x 8 mm in its cell, Gap / 2 in from each side of the cell, its front edges bevelled 0.4 mm so the
// joints read as grooves
#declare Bevel = 0.4;
#declare Brick = intersection {
  box { Gap / 2, <16, 9.6, 8> - Gap / 2 }
  plane { <-1, 0, -1>, -(Gap / 2 + Gap / 2 + Bevel) / sqrt(2) }
  plane { <1, 0, -1>, (16 - Gap / 2 - Gap / 2 - Bevel) / sqrt(2) }
  plane { <0, -1, -1>, -(Gap / 2 + Gap / 2 + Bevel) / sqrt(2) }
  plane { <0, 1, -1>, (9.6 - Gap / 2 - Gap / 2 - Bevel) / sqrt(2) }
}
union {
  #declare Row = 0;
  #while (Row < 4)
    #declare Column = 0;
    #while (Column < 4 - Row)
      object { Brick material { Snow } translate <Column * 16 + Row * 8, Row * 9.6, 0> }
      #declare Column = Column + 1;
    #end
    #declare Row = Row + 1;
  #end
  #if (Bridge > 0) subsurface { domain_cells Cells bridge_gaps Bridge }
  #elseif (Bridge < 0) subsurface { domain_cells Cells bridge_gaps on }
  #else subsurface { domain_cells Cells }
  #end
}
