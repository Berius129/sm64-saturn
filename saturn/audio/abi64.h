// Force-included into sm64/src/audio/synthesis.c for the 64-bit renderer (render.c).
// synthesis.c steps through its command list as u64 (cmd++), but on a 64-bit machine abi.h's
// commands are two pointer-sized words, 16 bytes: each overwrote half of the one before. Here
// every command is packed into its 8 bytes again, as on the N64: the first word, then the
// second as 32 bits. Addresses become signed offsets from gAudioHeap: everything the commands
// point at (the heap, the sound data) is in render.c's static arrays, well within 2 GB of it.
#ifndef SAT_ABI64_H
#define SAT_ABI64_H

#include <ultra64.h>

extern unsigned char gAudioHeap[];
#define SAT_APTR(p) ((u32) (s32) ((intptr_t) (p) - (intptr_t) gAudioHeap))
#define SAT_ACMD(pkt, a, b) (*(u64 *) (pkt) = ((u64) (u32) (a) << 32) | (u32) (b))

#undef aADPCMdec
#undef aClearBuffer
#undef aDMEMMove
#undef aEnvMixer
#undef aInterleave
#undef aLoadADPCM
#undef aLoadBuffer
#undef aMix
#undef aResample
#undef aSaveBuffer
#undef aSegment
#undef aSetBuffer
#undef aSetLoop
#undef aSetVolume
#undef aSetVolume32

#define aADPCMdec(pkt, f, s) SAT_ACMD(pkt, _SHIFTL(A_ADPCM, 24, 8) | _SHIFTL(f, 16, 8), SAT_APTR(s))
#define aClearBuffer(pkt, d, c) SAT_ACMD(pkt, _SHIFTL(A_CLEARBUFF, 24, 8) | _SHIFTL(d, 0, 24), (c))
#define aDMEMMove(pkt, i, o, c) SAT_ACMD(pkt, _SHIFTL(A_DMEMMOVE, 24, 8) | _SHIFTL(i, 0, 24), _SHIFTL(o, 16, 16) | _SHIFTL(c, 0, 16))
#define aEnvMixer(pkt, f, s) SAT_ACMD(pkt, _SHIFTL(A_ENVMIXER, 24, 8) | _SHIFTL(f, 16, 8), SAT_APTR(s))
#define aInterleave(pkt, l, r) SAT_ACMD(pkt, _SHIFTL(A_INTERLEAVE, 24, 8), _SHIFTL(l, 16, 16) | _SHIFTL(r, 0, 16))
#define aLoadADPCM(pkt, c, d) SAT_ACMD(pkt, _SHIFTL(A_LOADADPCM, 24, 8) | _SHIFTL(c, 0, 24), SAT_APTR(d))
#define aLoadBuffer(pkt, s) SAT_ACMD(pkt, _SHIFTL(A_LOADBUFF, 24, 8), SAT_APTR(s))
#define aMix(pkt, f, g, i, o) SAT_ACMD(pkt, _SHIFTL(A_MIXER, 24, 8) | _SHIFTL(f, 16, 8) | _SHIFTL(g, 0, 16), _SHIFTL(i, 16, 16) | _SHIFTL(o, 0, 16))
#define aResample(pkt, f, p, s) SAT_ACMD(pkt, _SHIFTL(A_RESAMPLE, 24, 8) | _SHIFTL(f, 16, 8) | _SHIFTL(p, 0, 16), SAT_APTR(s))
#define aSaveBuffer(pkt, s) SAT_ACMD(pkt, _SHIFTL(A_SAVEBUFF, 24, 8), SAT_APTR(s))
#define aSegment(pkt, s, b) SAT_ACMD(pkt, _SHIFTL(A_SEGMENT, 24, 8), _SHIFTL(s, 24, 8) | _SHIFTL(b, 0, 24))
#define aSetBuffer(pkt, f, i, o, c) SAT_ACMD(pkt, _SHIFTL(A_SETBUFF, 24, 8) | _SHIFTL(f, 16, 8) | _SHIFTL(i, 0, 16), _SHIFTL(o, 16, 16) | _SHIFTL(c, 0, 16))
#define aSetLoop(pkt, a) SAT_ACMD(pkt, _SHIFTL(A_SETLOOP, 24, 8), SAT_APTR(a))
#define aSetVolume(pkt, f, v, t, r) SAT_ACMD(pkt, _SHIFTL(A_SETVOL, 24, 8) | _SHIFTL(f, 16, 16) | _SHIFTL(v, 0, 16), _SHIFTL(t, 16, 16) | _SHIFTL(r, 0, 16))
#define aSetVolume32(pkt, f, v, tr) SAT_ACMD(pkt, _SHIFTL(A_SETVOL, 24, 8) | _SHIFTL(f, 16, 16) | _SHIFTL(v, 0, 16), (tr))

#endif
