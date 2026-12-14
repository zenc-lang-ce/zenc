// SPDX-License-Identifier: MIT
#ifndef ZEN_FEATURE_FLAGS_H
#define ZEN_FEATURE_FLAGS_H

/**
 * @file feature_flags.h
 * @brief Switches for behaviour that differs between release lines.
 *
 * Each flag guards its code with `#if FF_...`, so removing one is deleting its blocks.
 */

// No flags at the moment: 0.6 removed FF_COMPATIBILITY_0_5 with its blocks. The next release
// line adds its own (FF_COMPATIBILITY_0_6 for 0.7) as described in CONTRIBUTING.md.

#endif
