# drc-x264: x264 with the Wii U GamePad patches (b_drh_mode, no planar
# prediction, fixed pic_init_qp). GPL-2.0-or-later. Built with x264's NASM
# assembly when NASM is found (several times faster), plain C otherwise.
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
  target_compile_options(x264 PRIVATE $<$<COMPILE_LANGUAGE:C>:/W0 /O2 /std:c11 /utf-8>)
endif()

find_program(DRC_NASM nasm PATHS "$ENV{LOCALAPPDATA}/bin/NASM" "C:/Program Files/NASM")
if(DRC_NASM AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(CMAKE_ASM_NASM_COMPILER "${DRC_NASM}")
  enable_language(ASM_NASM)
  set(_x86 ${CMAKE_CURRENT_SOURCE_DIR}/common/x86)
  set(_asm const-a cabac-a dct-a deblock-a mc-a mc-a2 pixel-a predict-a quant-a cpu-a dct-64
           bitstream-a sad-a trellis-64)
  foreach(f ${_asm})
    target_sources(x264 PRIVATE ${_x86}/${f}.asm)
  endforeach()
  target_sources(x264 PRIVATE common/x86/mc-c.c common/x86/predict-c.c)
  set_source_files_properties(${_asm} PROPERTIES LANGUAGE ASM_NASM)
  # NASM sees only these flags (the C defines below are not passed to it).
  set(CMAKE_ASM_NASM_FLAGS "-I${_x86}/ -DARCH_X86_64=1 -DHAVE_ALIGNED_STACK=1 -DHIGH_BIT_DEPTH=0 -DBIT_DEPTH=8")
  set(CMAKE_ASM_NASM_OBJECT_FORMAT win64)
  target_compile_definitions(x264 PRIVATE $<$<COMPILE_LANGUAGE:C>:HAVE_MMX=1>)
  message(STATUS "drc-x264: NASM assembly enabled (${DRC_NASM})")
else()
  message(STATUS "drc-x264: NASM not found, plain C build")
endif()
