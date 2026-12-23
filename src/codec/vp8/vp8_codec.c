// SPDX-License-Identifier: GPL-2.0-or-later
/* VP8 VA-buffer assembly adapted from CerteKim/iris-vaapi-sc8180. */

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "codec/codec_internal.h"

struct vp8_codec {
	uint8_t *slice_data;
	size_t slice_length;
	size_t slice_capacity;
	uint8_t *au_data;
	size_t au_length;
	size_t au_capacity;
	VAPictureParameterBufferVP8 pic;
	VASliceParameterBufferVP8 slice;
	bool has_pic;
	bool has_slice;
};

static int vp8_supports_profile(VAProfile profile)
{
	return profile == VAProfileVP8Version0_3;
}

static enum vpu_pixel_format vp8_pixel_format(VAProfile profile)
{
	return VPU_PIXEL_FORMAT_NV12;
}

static void *vp8_create(VAProfile profile, unsigned int width,
			unsigned int height)
{
	return calloc(1, sizeof(struct vp8_codec));
}

static void vp8_destroy(void *private)
{
	struct vp8_codec *codec = private;

	free(codec->slice_data);
	free(codec->au_data);
	free(codec);
}

static void vp8_reconfigure(void *private, unsigned int width,
			    unsigned int height)
{
}

static void vp8_reset_session(void *private)
{
}

static void vp8_begin_picture(void *private)
{
	struct vp8_codec *codec = private;

	codec->slice_length = 0;
	codec->au_length = 0;
	codec->has_pic = false;
	codec->has_slice = false;
}

static void vp8_finish_picture(void *private)
{
	vp8_begin_picture(private);
}

static int vp8_render(void *private, VABufferType type, const void *data,
		      size_t size, unsigned int elements)
{
	struct vp8_codec *codec = private;

	if (type == VAPictureParameterBufferType) {
		if (!data || size < sizeof(codec->pic))
			return -EINVAL;
		memcpy(&codec->pic, data, sizeof(codec->pic));
		codec->has_pic = true;
		return 0;
	}
	if (type == VASliceParameterBufferType) {
		if (!data || size < sizeof(codec->slice))
			return -EINVAL;
		memcpy(&codec->slice, data, sizeof(codec->slice));
		codec->has_slice = true;
		return 0;
	}
	if (type != VASliceDataBufferType)
		return 0;
	return vpu_codec_append(&codec->slice_data, &codec->slice_length,
		&codec->slice_capacity, data, size, 0);
}

static int vp8_has_uncompressed_header(const uint8_t *data, size_t len,
				       unsigned int key_frame)
{
	if (len < (key_frame ? 3u : 10u))
		return 0;
	if ((data[0] & 1u) != (key_frame & 1u))
		return 0;
	if (!key_frame &&
	    (data[3] != 0x9du || data[4] != 0x01u || data[5] != 0x2au))
		return 0;
	return 1;
}

static int vp8_build_access_unit(void *private,
				 struct vpu_codec_access_unit *unit)
{
	struct vp8_codec *codec = private;
	unsigned int key_frame, header_len;
	uint32_t first_part_size = 0;
	const uint8_t *payload;
	size_t payload_len;
	uint8_t hdr[10];
	uint32_t tag;
	int ret;

	if (!codec->slice_length)
		return -EINVAL;

	/* Raw-frame passthrough when no VA picture/slice parameters are present
	 * (e.g. unit tests) or when the client kept the uncompressed chunk at
	 * offset 0 and pointed slice_data_offset past it (Chrome). */
	if (!codec->has_pic || !codec->has_slice) {
		int key;

		if (codec->slice_length < 3)
			return -EINVAL;
		key = (codec->slice_data[0] & 1u) == 0;
		if (key && !vp8_has_uncompressed_header(codec->slice_data,
							codec->slice_length, 0))
			return -EINVAL;
		unit->data = codec->slice_data;
		unit->size = codec->slice_length;
		unit->random_access = key;
		return 0;
	}

	key_frame = codec->pic.pic_fields.bits.key_frame & 1u;
	header_len = key_frame ? 3u : 10u;

	if (codec->slice.slice_data_offset >= header_len &&
	    vp8_has_uncompressed_header(codec->slice_data, codec->slice_length,
					key_frame)) {
		unit->data = codec->slice_data;
		unit->size = codec->slice_length;
		unit->random_access = key_frame == 0;
		return 0;
	}

	/* FFmpeg's vaapi_vp8 strips the 3-byte/10-byte uncompressed data chunk
	 * before creating VASliceDataBufferType (slice_data_offset == 0).
	 * Reconstruct the exact RFC 6386 §9.1 frame tag (and keyframe header)
	 * from VAPictureParameterBufferVP8 + VASliceParameterBufferVP8. */
	if (codec->slice.slice_data_offset > codec->slice_length)
		return -EINVAL;
	payload = codec->slice_data + codec->slice.slice_data_offset;
	payload_len = codec->slice_length - codec->slice.slice_data_offset;
	if (codec->slice.slice_data_size && codec->slice.slice_data_size < payload_len)
		payload_len = codec->slice.slice_data_size;
	if (!payload_len)
		return -EINVAL;

	if (codec->slice.num_of_partitions >= 2 && codec->slice.num_of_partitions <= 9) {
		uint64_t tail = (uint64_t)(codec->slice.num_of_partitions - 2u) * 3u;

		for (unsigned int i = 1; i < codec->slice.num_of_partitions; i++)
			tail += codec->slice.partition_size[i];
		if (tail < payload_len)
			first_part_size = (uint32_t)(payload_len - tail);
	}
	if (!first_part_size)
		first_part_size = codec->slice.partition_size[0] +
				  ((codec->slice.macroblock_offset + 7u) >> 3);
	if (!first_part_size || first_part_size > 0x7ffffu ||
	    first_part_size > payload_len)
		return -EINVAL;

	/* VA-API omits show_frame from VAPictureParameterBufferVP8; setting
	 * show_frame=1 does not alter VP8 decoding or DPB refresh, and keeps
	 * stateful VPU output 1:1 with submitted VA pictures. */
	tag = key_frame |
	      ((codec->pic.pic_fields.bits.version & 7u) << 1) |
	      (1u << 4) |
	      ((first_part_size & 0x7ffffu) << 5);
	hdr[0] = (uint8_t)(tag & 0xffu);
	hdr[1] = (uint8_t)((tag >> 8) & 0xffu);
	hdr[2] = (uint8_t)((tag >> 16) & 0xffu);
	if (!key_frame) {
		if (!codec->pic.frame_width || !codec->pic.frame_height ||
		    codec->pic.frame_width > 0x3fffu ||
		    codec->pic.frame_height > 0x3fffu)
			return -EINVAL;
		hdr[3] = 0x9du;
		hdr[4] = 0x01u;
		hdr[5] = 0x2au;
		hdr[6] = (uint8_t)(codec->pic.frame_width & 0xffu);
		hdr[7] = (uint8_t)((codec->pic.frame_width >> 8) & 0x3fu);
		hdr[8] = (uint8_t)(codec->pic.frame_height & 0xffu);
		hdr[9] = (uint8_t)((codec->pic.frame_height >> 8) & 0x3fu);
	}

	codec->au_length = 0;
	ret = vpu_codec_append(&codec->au_data, &codec->au_length,
			       &codec->au_capacity, hdr, header_len, 0);
	if (ret)
		return ret;
	ret = vpu_codec_append(&codec->au_data, &codec->au_length,
			       &codec->au_capacity, payload, payload_len, 0);
	if (ret)
		return ret;
	unit->data = codec->au_data;
	unit->size = codec->au_length;
	unit->random_access = key_frame == 0;
	return 0;
}

const struct vpu_codec_ops vpu_vp8_codec_ops = {
	.name = "vp8",
	.supports_profile = vp8_supports_profile,
	.id = VPU_CODEC_VP8,
	.pixel_format = vp8_pixel_format,
	.create = vp8_create,
	.destroy = vp8_destroy,
	.reconfigure = vp8_reconfigure,
	.reset_session = vp8_reset_session,
	.begin_picture = vp8_begin_picture,
	.finish_picture = vp8_finish_picture,
	.render = vp8_render,
	.build_access_unit = vp8_build_access_unit,
};
