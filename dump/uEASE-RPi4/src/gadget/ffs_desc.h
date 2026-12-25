/*
 * FunctionFS descriptor and string blobs for the uEASE interface:
 * one vendor interface (FF/01/01, "Bulk-LoopBack") with bulk OUT 0x01 and
 * bulk IN 0x82, as on the original. FUNCTIONFS_VIRTUAL_ADDR keeps these
 * endpoint numbers visible to the host whatever the UDC assigns, and
 * FUNCTIONFS_ALL_CTRL_RECIP / CONFIG0_SETUP route the vendor control
 * request (recipient device, wIndex 1) to us.
 */
#ifndef UEASE_FFS_DESC_H
#define UEASE_FFS_DESC_H

#include <stddef.h>
#include <stdint.h>

#define UEASE_EP_OUT 0x01
#define UEASE_EP_IN  0x82
#define UEASE_FS_MPS 64
#define UEASE_HS_MPS 512
#define UEASE_INTERFACE_STRING "Bulk-LoopBack"

/* Build the blobs into buf; return their length (0 if buf is too small). */
size_t ffs_build_descriptors(uint8_t *buf, size_t size);
size_t ffs_build_strings(uint8_t *buf, size_t size);

#endif
