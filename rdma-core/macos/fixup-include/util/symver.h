/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for upstream's util/symver.h, whose fallback needs alias(). */
/*
 * Same guard as upstream's header, so that upstream's is never read after
 * this one.
 */
#ifndef __UTIL_SYMVER_H
#define __UTIL_SYMVER_H

#include <config.h>
#include <ccan/str.h>

/*
 * Mach-O has no symbol versions, and the library exports one definition
 * per name (its export list is made from libibverbs.map.in). So:
 *
 * - LATEST_SYMVER_FUNC() is the public function itself, defined under its
 *   public name; the public header's declaration of it is the prototype
 *   that -Wmissing-prototypes asks for. The internal name
 *   __<public>_<uniq> of the other modes does not exist: in libibverbs no
 *   code calls a function by that name.
 * - COMPAT_SYMVER_FUNC() is an unused static function that the compiler
 *   drops, as in upstream's static-library mode.
 *
 * The version strings are ignored.
 */
#define COMPAT_SYMVER_FUNC(_public_sym, _uniq, _ver_str, _ret, ...)            \
	static inline __attribute__((unused))                                  \
		_ret __##_public_sym##_##_uniq(__VA_ARGS__)

#define LATEST_SYMVER_FUNC(_public_sym, _uniq, _ver_str, _ret, ...)            \
	extern _ret _public_sym(__VA_ARGS__)

#endif /* __UTIL_SYMVER_H */
