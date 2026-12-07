// subsurface { bridge_gaps } on a method 2 body: a wall of white bricks 8 mm wide with air gaps between them (Joint 0),
// overlapping by Overlap mm instead (Joint 1), or with the gaps and the union's bridge_gaps Bridge (-1 writes no item,
// -2 writes on, -3 off). Light comes in low from the left, so bricks right of the first are lit through their neighbours' light
// as much as by their own faces. Buried 1 puts a volume light inside the second brick of the bottom row. Parts 1 adds two
// spheres PartsGapMM apart as a second body with the same bridge_gaps, to show what too wide a bridge fuses; Bricks 0
// leaves the wall out.
#version 3.7;
#ifndef (Joint) #declare Joint = 0; #end
#ifndef (Bridge) #declare Bridge = -1; #end
#ifndef (GapMM) #declare GapMM = 0.2; #end
#ifndef (Overlap) #declare Overlap = 0.1; #end
#ifndef (Buried) #declare Buried = 0; #end
#ifndef (Parts) #declare Parts = 0; #end
#ifndef (Bricks) #declare Bricks = 1; #end
#ifndef (PartsGapMM) #declare PartsGapMM = 1; #end
#ifndef (Cells) #declare Cells = 4000; #end
global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 samples 1, 1 } }
#if (Bricks) camera { location <13, 30, -70> look_at <13, 6, 0> right x * image_width / image_height angle 32 }
#else camera { location <-8.5, 12, -45> look_at <-8.5, 6, 4> right x * image_width / image_height angle 32 }
#end
light_source { <-80, 30, -40>, rgb 1.2 }
light_source { <30, 60, -120>, rgb 0.25 }
#declare Snow = material {
  texture { pigment { rgb 0.9 } finish { ambient 0 diffuse 0.95 subsurface { translucency 0.5 } } }
  interior { ior 1.31 }
}
// Joint 0: each brick is 8 mm less GapMM wide and deep in its cell, 9.6 mm less GapMM tall; Joint 1: Overlap mm into each neighbour.
#declare Half = (Joint = 1 ? -Overlap / 2 : GapMM / 2);
#declare Brick = box { <Half, Half, Half>, <8 - Half, 9.6 - Half, 8 - Half> material { Snow } }
#macro BridgeItem()
  #if (Bridge = -2) subsurface { domain_cells Cells bridge_gaps on }
  #elseif (Bridge = -3) subsurface { domain_cells Cells bridge_gaps off }
  #elseif (Bridge >= 0) subsurface { domain_cells Cells bridge_gaps Bridge }
  #else subsurface { domain_cells Cells }
  #end
#end
#if (Bricks) union {
  #declare Row = 0;
  #while (Row < 2)
    #declare Column = 0;
    #while (Column < 4 - Row)
      object { Brick translate <Column * 8 + Row * 4, Row * 9.6, 0> }
      #declare Column = Column + 1;
    #end
    #declare Row = Row + 1;
  #end
  BridgeItem()
} #end
#if (Buried)
  sphere { <12, 4.8, 4>, 1.5 pigment { rgbt 1 } hollow
    interior { light { brightness 400 lumens samples 16 } }
  }
#end
#if (Parts)
  union {
    sphere { <-14, 6, 4>, 5 material { Snow } }
    sphere { <-14 + 10 + PartsGapMM, 6, 4>, 5 material { Snow } }
    BridgeItem()
  }
#end
plane { y, 0 pigment { rgb 0.2 } }
