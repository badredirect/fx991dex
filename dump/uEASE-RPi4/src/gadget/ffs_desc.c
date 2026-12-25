#include "ffs_desc.h"

#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <string.h>

struct blob {
	uint8_t *p;
	size_t len, size;
};

static void put(struct blob *b, const void *data, size_t n)
{
	if (b->len + n <= b->size)
		memcpy(b->p + b->len, data, n);
	b->len += n;
}

static void put_le32(struct blob *b, uint32_t v)
{
	uint8_t x[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	put(b, x, 4);
}

static void put_le16(struct blob *b, uint16_t v)
{
	uint8_t x[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
	put(b, x, 2);
}

static void patch_le32(struct blob *b, size_t off, uint32_t v)
{
	if (off + 4 <= b->size) {
		b->p[off] = (uint8_t)v;
		b->p[off + 1] = (uint8_t)(v >> 8);
		b->p[off + 2] = (uint8_t)(v >> 16);
		b->p[off + 3] = (uint8_t)(v >> 24);
	}
}

static void put_interface(struct blob *b, uint16_t mps)
{
	const uint8_t intf[9] = {
		9, USB_DT_INTERFACE, 0, 0, 2, 0xFF, 1, 1, 1, /* iInterface: string 1 of ours */
	};
	put(b, intf, sizeof(intf));
	const uint8_t out[7] = { 7, USB_DT_ENDPOINT, UEASE_EP_OUT, USB_ENDPOINT_XFER_BULK,
				 (uint8_t)mps, (uint8_t)(mps >> 8), 0 };
	const uint8_t in[7] = { 7, USB_DT_ENDPOINT, UEASE_EP_IN, USB_ENDPOINT_XFER_BULK,
				(uint8_t)mps, (uint8_t)(mps >> 8), 0 };
	put(b, out, sizeof(out));
	put(b, in, sizeof(in));
}

size_t ffs_build_descriptors(uint8_t *buf, size_t size)
{
	struct blob b = { buf, 0, size };
	put_le32(&b, FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
	put_le32(&b, 0); /* length, patched below */
	put_le32(&b, FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_VIRTUAL_ADDR |
			     FUNCTIONFS_ALL_CTRL_RECIP | FUNCTIONFS_CONFIG0_SETUP);
	put_le32(&b, 3); /* fs_count */
	put_le32(&b, 3); /* hs_count */
	put_interface(&b, UEASE_FS_MPS);
	put_interface(&b, UEASE_HS_MPS);
	patch_le32(&b, 4, (uint32_t)b.len);
	return b.len <= size ? b.len : 0;
}

size_t ffs_build_strings(uint8_t *buf, size_t size)
{
	struct blob b = { buf, 0, size };
	put_le32(&b, FUNCTIONFS_STRINGS_MAGIC);
	put_le32(&b, 0);
	put_le32(&b, 1); /* str_count */
	put_le32(&b, 1); /* lang_count */
	put_le16(&b, 0x0409);
	put(&b, UEASE_INTERFACE_STRING, sizeof(UEASE_INTERFACE_STRING)); /* with NUL */
	patch_le32(&b, 4, (uint32_t)b.len);
	return b.len <= size ? b.len : 0;
}
