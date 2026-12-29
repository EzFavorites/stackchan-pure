#pragma once

#include "tweetnacl.h"

#define FOR(i,n) for (i = 0;i < n;++i)
#define sv static void

typedef unsigned char u8;
typedef unsigned long u32;
typedef unsigned long long u64;
typedef long long i64;
typedef i64 gf[16];

extern void randombytes(u8 *,u64);
/* Cooperative scheduler point for CPU-bound crypto. The device build
 * implements this as one FreeRTOS tick; host tests use a counter so the
 * chunked-hash path is provably exercised. Calling it between two SHA-512
 * block runs is safe: crypto_hashblocks() carries its state in the output
 * buffer, so splitting a block-aligned run into pieces yields the same
 * digest. A no-op implementation is valid for a scheduler-less target. */
extern void sc_ota_yield(void);

static const u8
  _0[16],
  _9[32] = {9};
static const gf
  gf0,
  gf1 = {1},
  _121665 = {0xDB41,1},
  D = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070, 0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203},
  D2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0, 0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406},
  X = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c, 0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169},
  Y = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666},
  I = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43, 0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};

u64 dl64(const u8 *x);
void ts64(u8 *x,u64 u);
void set25519(gf r,const gf a);
void sel25519(gf p,gf q,int b);
void pack25519(u8 *o,const gf n);
void unpack25519(gf o,const u8 *n);
void A(gf o,const gf a,const gf b);
void Z(gf o,const gf a,const gf b);
void M(gf o,const gf a,const gf b);
void S(gf o,const gf a);
void inv25519(gf o,const gf i);
void pow2523(gf o,const gf i);
int neq25519(const gf a,const gf b);
u8 par25519(const gf a);
