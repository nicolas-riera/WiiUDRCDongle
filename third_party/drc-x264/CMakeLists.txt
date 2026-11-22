# drc-x264: x264 with the Wii U GamePad patches (b_drh_mode, no planar
# prediction, fixed pic_init_qp). GPL-2.0-or-later. Built without asm for now.
add_library(x264 STATIC
  common/mc.c common/predict.c common/pixel.c common/macroblock.c
  common/frame.c common/dct.c common/cpu.c common/cabac.c
  common/common.c common/osdep.c common/rectangle.c
  common/set.c common/quant.c common/deblock.c common/vlc.c
  common/mvpred.c common/bitstream.c
  encoder/analyse.c encoder/me.c encoder/ratecontrol.c
  encoder/set.c encoder/macroblock.c encoder/cabac.c
  encoder/cavlc.c encoder/encoder.c encoder/lookahead.c
)
target_include_directories(x264 PRIVATE msvc . PUBLIC .)
target_include_directories(x264 PUBLIC msvc)
# __ICL selects osdep.h's MSVC-compatible branches (inline, align, forceinline).
target_compile_definitions(x264 PRIVATE __ICL=1 _CRT_SECURE_NO_WARNINGS)
if(MSVC)
  target_compile_options(x264 PRIVATE /W0 /O2 /std:c11 /utf-8)
endif()
