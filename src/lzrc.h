#ifndef LZRC_H
#define LZRC_H
u32 lzrc_pack(const u8 *in, u32 n, u8 *out, u32 max);
u32 lzrc_unpack(const u8 *in, u32 n, u8 *out, u32 max);
#endif
