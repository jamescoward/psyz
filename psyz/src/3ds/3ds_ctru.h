// SPDX-License-Identifier: MPL-2.0
// libctru and citro3d for files that also include PSY-Z headers.
//
// Both define s32 and u32: PSY-Z as int and unsigned int (the PS1 SDK types,
// shared with the decompiled libraries), libctru as int32_t and uint32_t,
// which newlib makes long and unsigned long on ARM. Same size, different C
// types, so they cannot both be typedefs in one file. libctru's are renamed
// while its headers are read; its functions take the same 32-bit values.
// Include this first, before any PSY-Z header.
#ifndef PSYZ_3DS_CTRU_H
#define PSYZ_3DS_CTRU_H

#define s32 ctru_s32
#define u32 ctru_u32
#include <3ds.h>
#include <citro3d.h>
#undef s32
#undef u32

#include <psyz/types.h>

#endif
