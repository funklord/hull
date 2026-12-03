/* tcg.h -- the CPU an x86_64 guest is given under qemu's TCG, by the
 * qemu engine's emu class, the cuttlefish engine and the pc engine. */

#ifndef HULL_ENGINE_TCG_H
#define HULL_ENGINE_TCG_H

/* qemu's max CPU less AVX, AVX2, FMA, F16C, AVX-VNNI and the VEX forms of
 * VAES and VPCLMULQDQ -- names every qemu since 6.0 knows, as qemu refuses
 * one it does not; TCG has no AVX-512 to remove. qemu's TCG reads the
 * whole operand of VMASKMOVPS/PD and VPMASKMOVD/Q before masking, so a
 * masked load whose masked-out lanes cross into an unmapped page faults
 * where hardware does not: Qt's AVX2 raster blending crashes on it, and
 * max less AVX runs it clean (measured 2026-12-03, project.md sections
 * 5.3 and 5.4). Masking AVX2 alone is not enough: Qt then reaches AVX2
 * code through a dispatch that still finds AVX, and dies of SIGILL. */
#define HULL_TCG_LESS_AVX ",-avx,-avx2,-fma,-f16c,-avx-vnni,-vaes,-vpclmulqdq"
#define HULL_TCG_X86_CPU  "max" HULL_TCG_LESS_AVX

#endif
