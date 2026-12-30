#ifndef JB_UTF8_H
#define JB_UTF8_H

/** @file utf8.h
 * Length-based UTF-8 for Unicode scalar values, including U+0000.
 * Functions allocate no memory and leave ordinary outputs unchanged on failure.
 * Input, output and result objects must not overlap.
 */
#include "jb/status.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Decode the first scalar in input, without consuming later bytes.
 * @param input Bytes; NULL is allowed only when length is zero.
 * @param length Available bytes, without an implied terminator.
 * @param out_scalar Required result, from U+0000 through U+10FFFF excluding surrogates.
 * @param out_consumed Required result, between one and four bytes.
 * @return HAL_OK, HAL_EINVAL for invalid pointers, or HAL_EPROTO for invalid
 * or incomplete UTF-8 (including empty input). Overlong encodings are rejected.
 */
hal_status_t jb_utf8_decode(const char *input, size_t length, uint32_t *out_scalar,
                            size_t *out_consumed);

/** Encode one Unicode scalar, without a terminator or partial output.
 * @param scalar Unicode scalar value; surrogates and values above U+10FFFF fail.
 * @param buffer Destination; NULL with capacity zero measures the required bytes.
 * @param capacity Available destination bytes.
 * @param required Required result; receives one through four bytes even on overflow.
 * @return HAL_OK, HAL_EINVAL for invalid arguments/scalars, or HAL_EOVERFLOW.
 */
hal_status_t jb_utf8_encode(uint32_t scalar, char *buffer, size_t capacity, size_t *required);

/** Validate exactly length bytes; embedded NUL is a valid scalar.
 * @param input Bytes; NULL is allowed for zero length.
 * @param length Number of bytes to validate.
 * @param error_offset Optional first invalid sequence's lead-byte offset;
 * receives SIZE_MAX on success and is unchanged for invalid arguments.
 * @return HAL_OK, HAL_EINVAL for invalid arguments, or HAL_EPROTO.
 */
hal_status_t jb_utf8_validate(const char *input, size_t length, size_t *error_offset);

/** Tell whether a scalar is a control character: U+0000 through U+001F, U+007F
 * or U+0080 through U+009F, the Unicode category Cc. Tabs and line ends count.
 * @param scalar Unicode scalar value.
 */
bool jb_utf8_is_control(uint32_t scalar);

/** Copy the longest leading part of input that is valid UTF-8 and fits, then a
 * terminating NUL. Copying stops before the first invalid or incomplete
 * sequence and never splits a scalar; embedded NUL is copied like any scalar.
 * Suits diagnostic text that may be shortened or come from another library.
 * @param input Bytes; NULL is allowed only when length is zero.
 * @param length Number of input bytes.
 * @param buffer Required destination of capacity bytes.
 * @param capacity Destination size including the terminator; at least 1.
 * @param copied Optional result: bytes copied before the terminator.
 * @return HAL_OK, also for a shortened copy, or HAL_EINVAL for invalid
 * arguments, which leave buffer and copied unchanged.
 */
hal_status_t jb_utf8_copy_valid_prefix(const char *input, size_t length, char *buffer,
                                       size_t capacity, size_t *copied);

#ifdef __cplusplus
}
#endif
#endif
