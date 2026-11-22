/* Hand-written x264 configuration for MSVC (single-threaded). HAVE_MMX comes
 * from CMake: 1 when the NASM assembly is built. */
#define HAVE_MALLOC_H 0
#define ARCH_X86_64 1
#define SYS_WINDOWS 1
#define HAVE_LOG2F 1
#define HAVE_GPL 1
#define HAVE_INTERLACED 1
#define HAVE_ALTIVEC 0
#define HAVE_ALTIVEC_H 0
#ifndef HAVE_MMX
#define HAVE_MMX 0
#endif
#define HAVE_ARMV6 0
#define HAVE_ARMV6T2 0
#define HAVE_NEON 0
#define HAVE_BEOSTHREAD 0
#define HAVE_POSIXTHREAD 0
#define HAVE_WIN32THREAD 0
#define HAVE_THREAD 0
#define HAVE_SWSCALE 0
#define HAVE_LAVF 0
#define HAVE_FFMS 0
#define HAVE_GPAC 0
#define HAVE_AVS 0
#define HAVE_VECTOREXT 0
#define HAVE_CPU_COUNT 0
#define HAVE_OPENCL 0
#define HAVE_THP 0
#define HAVE_LSMASH 0
#define HAVE_32B_STACK_ALIGNMENT 0
#define HIGH_BIT_DEPTH 0
#define X264_VERSION " r140 drc"
