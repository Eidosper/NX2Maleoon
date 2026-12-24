// MLN ABI shims: one function per guest graphics import, selected by mln_hle_lookup() when LARECOMP_BACKEND=mln.
// The table is filled in slice by slice (M2-b); mln_abi_available() stays 0 until the whole M1 surface is covered.
#pragma once
#include "mln.h"

#ifdef __cplusplus
extern "C" {
#endif

HostFn mln_shim_lookup(const char *name);
int mln_shim_count(void);

// Remaining slices (mln_shim_more.c): command buffer recording (56), textures/views/pools (34), samplers (16),
// device handles / proc address (3), programs (4).  mln_shim_lookup() falls through to this table.
HostFn mln_shim_more_lookup(const char *name);
int mln_shim_more_count(void);

#ifdef __cplusplus
}
#endif