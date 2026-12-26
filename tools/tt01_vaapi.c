/*
 * VA-API driver for the video decoder of the NTT Docomo TT01 (hi3798cv200_vdh):
 * hands H.264 from Firefox, mpv, ffmpeg... to the kernel's V4L2 stateless API.
 *
 * It sets the controls without media requests, because Firefox's sandbox allows
 * /dev/video* but not /dev/media*. So a slice waits until the last one is done.
 *
 * libva looks for the name of the GPU's DRM driver:
 *   gcc -O2 -Wall -shared -fPIC -Wl,-z,nodelete -o panfrost_drv_video.so tt01_vaapi.c
 *   install -m 644 panfrost_drv_video.so /usr/lib/aarch64-linux-gnu/dri/
 *
 * shortcut: H.264 only, no upload and no post-processing; add them when the
 * kernel driver gets another codec or an application asks for them.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>

#define DRIVER		"hi3798cv200-vdh"
#define MAX_DST		32
#define MAX_PARKED	4
#define MAX_OBJECTS	4096
#define TIMEOUT_MS	3000

#define FOURCC_NV12	0x3231564e	/* these are DRM's */
#define FOURCC_R8	0x20203852
#define FOURCC_GR88	0x38385247

enum type { FREE, CONTEXT, SURFACE, BUFFER, IMAGE };

struct context {
	enum type type;
	int video;
	unsigned int asked_width, asked_height;
	unsigned int width, height, stride;
	struct { void *map; size_t size; bool busy; } src;	/* one slice */
	struct surface *dst[MAX_DST];	/* owners of the capture buffers */
	int dst_fd[MAX_DST];
	unsigned int num_dst, next_dst;
	bool dst_busy[MAX_DST];
	bool streaming;
	uint64_t pictures;

	/* the picture between vaBeginPicture and vaEndPicture */
	struct surface *target;
	VAPictureParameterBufferH264 pic;
	VAIQMatrixBufferH264 iq;
	bool have_pic, have_iq;
	VASliceParameterBufferH264 *slices;
	unsigned int num_slices, max_slices, num_data;	/* num_data: slices with data */
	uint8_t *data;
	size_t data_size, data_max, *offsets;
};

struct surface {
	enum type type;
	unsigned int width, height;
	/* The memory outlives the context: others may still show the picture. */
	struct context *ctx;
	unsigned int index, stride, coded_height;
	int dmabuf;
	void *map;
	size_t size;
	uint64_t ts;
	bool error;
};

struct buffer {
	enum type type;
	VABufferType va_type;
	unsigned int size, num;
	void *data;
	bool borrowed;		/* data is a surface */
};

struct image {
	enum type type;
	VAImage va;
};

struct driver {
	pthread_mutex_t lock;
	void *objects[MAX_OBJECTS];
};

#define DRV(va)		((struct driver *)(va)->pDriverData)
#define LOCKED(va)	__attribute__((cleanup(unlock))) pthread_mutex_t *lock_ = &DRV(va)->lock; \
			pthread_mutex_lock(lock_)

static void unlock(pthread_mutex_t **lock)
{
	pthread_mutex_unlock(*lock);
}

static int xioctl(int fd, unsigned long req, void *arg)
{
	int ret;

	do
		ret = ioctl(fd, req, arg);
	while (ret < 0 && errno == EINTR);
	return ret;
}

static void *get(VADriverContextP va, unsigned int id, enum type type)
{
	enum type *obj = id - 1 < MAX_OBJECTS ? DRV(va)->objects[id - 1] : NULL;

	return obj && *obj == type ? obj : NULL;
}

static void *new_object(VADriverContextP va, enum type type, size_t size, unsigned int *id)
{
	void **objects = DRV(va)->objects;

	for (int i = 0; i < MAX_OBJECTS; i++) {
		if (objects[i])
			continue;
		objects[i] = calloc(1, size);
		if (!objects[i])
			return NULL;
		*(enum type *)objects[i] = type;
		*id = i + 1;
		return objects[i];
	}
	return NULL;
}

static void free_object(VADriverContextP va, unsigned int id)
{
	free(DRV(va)->objects[id - 1]);
	DRV(va)->objects[id - 1] = NULL;
}

/* ---- V4L2 ---- */

static bool wait_src(struct context *c)
{
	struct pollfd p = { .fd = c->video, .events = POLLOUT };
	struct v4l2_buffer buf = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP,
	};

	if (!c->src.busy)
		return true;
	if (poll(&p, 1, TIMEOUT_MS) != 1 || xioctl(c->video, VIDIOC_DQBUF, &buf))
		return false;
	c->src.busy = false;
	return true;
}

static VAStatus sync_surface(struct surface *s)
{
	struct context *c = s->ctx;

	while (c && c->dst_busy[s->index]) {
		struct pollfd p = { .fd = c->video, .events = POLLIN };
		struct v4l2_buffer buf = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
		};

		if (poll(&p, 1, TIMEOUT_MS) != 1 || xioctl(c->video, VIDIOC_DQBUF, &buf))
			return VA_STATUS_ERROR_TIMEDOUT;
		c->dst_busy[buf.index] = false;
		if (c->dst[buf.index])
			c->dst[buf.index]->error = buf.flags & V4L2_BUF_FLAG_ERROR;
	}
	return VA_STATUS_SUCCESS;
}

static void release_memory(struct surface *s)
{
	if (s->ctx) {
		sync_surface(s);
		s->ctx->dst[s->index] = NULL;
		s->ctx = NULL;
	}
	if (s->map)
		munmap(s->map, s->size);
	if (s->dmabuf >= 0)
		close(s->dmabuf);
	s->map = NULL;
	s->dmabuf = -1;
}

/* A surface gets its memory from the first context that decodes into it. */
static VAStatus bind_surface(struct context *c, struct surface *s)
{
	struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	unsigned int i, n;

	if (s->ctx == c)
		return sync_surface(s);
	release_memory(s);

	/* The oldest one first: a picture of the last decoder may still be on the screen. */
	for (n = 0; n < c->num_dst; n++) {
		i = (c->next_dst + n) % c->num_dst;
		if (!c->dst[i] && !c->dst_busy[i])
			break;
	}
	if (n == c->num_dst) {
		struct v4l2_create_buffers create = { .count = 1, .memory = V4L2_MEMORY_MMAP };
		struct v4l2_exportbuffer exp = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .flags = O_RDONLY | O_CLOEXEC,
		};

		create.format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		if (n == MAX_DST || xioctl(c->video, VIDIOC_G_FMT, &create.format) ||
		    xioctl(c->video, VIDIOC_CREATE_BUFS, &create) || !create.count)
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		i = exp.index = c->num_dst++;
		c->dst_fd[i] = xioctl(c->video, VIDIOC_EXPBUF, &exp) ? -1 : exp.fd;
	}
	c->next_dst = i + 1;
	if (!c->streaming) {
		if (xioctl(c->video, VIDIOC_STREAMON, &type))
			return VA_STATUS_ERROR_OPERATION_FAILED;
		c->streaming = true;
	}
	buf.index = i;
	if (xioctl(c->video, VIDIOC_QUERYBUF, &buf))
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	s->dmabuf = fcntl(c->dst_fd[i], F_DUPFD_CLOEXEC, 0);
	if (s->dmabuf < 0)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	s->size = buf.length;
	s->map = mmap(NULL, s->size, PROT_READ, MAP_SHARED, c->video, buf.m.offset);
	if (s->map == MAP_FAILED) {
		s->map = NULL;
		release_memory(s);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}
	s->ctx = c;
	s->index = i;
	s->stride = c->stride;
	s->coded_height = c->height;
	c->dst[i] = s;
	return VA_STATUS_SUCCESS;
}

static int open_video(void)
{
	struct v4l2_capability cap;
	char path[32];

	for (int i = 0; i < 16; i++) {
		int fd;

		snprintf(path, sizeof(path), "/dev/video%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		if (!xioctl(fd, VIDIOC_QUERYCAP, &cap) && !strcmp((char *)cap.driver, DRIVER))
			return fd;
		close(fd);
	}
	return -1;
}

/* ---- H.264 ---- */

static struct surface *ref_surface(VADriverContextP va, const VAPictureH264 *p)
{
	return p->flags & VA_PICTURE_H264_INVALID ? NULL : get(va, p->picture_id, SURFACE);
}

static void fill_picture(VADriverContextP va, struct context *c,
			 struct v4l2_ctrl_h264_sps *sps, struct v4l2_ctrl_h264_pps *pps,
			 struct v4l2_ctrl_h264_scaling_matrix *scaling,
			 struct v4l2_ctrl_h264_decode_params *dec)
{
	const VAPictureParameterBufferH264 *p = &c->pic;

	sps->profile_idc = 100;
	sps->level_idc = 41;
	sps->chroma_format_idc = p->seq_fields.bits.chroma_format_idc;
	sps->bit_depth_luma_minus8 = p->bit_depth_luma_minus8;
	sps->bit_depth_chroma_minus8 = p->bit_depth_chroma_minus8;
	sps->log2_max_frame_num_minus4 = p->seq_fields.bits.log2_max_frame_num_minus4;
	sps->pic_order_cnt_type = p->seq_fields.bits.pic_order_cnt_type;
	sps->log2_max_pic_order_cnt_lsb_minus4 =
		p->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4;
	sps->max_num_ref_frames = p->num_ref_frames;
	sps->pic_width_in_mbs_minus1 = p->picture_width_in_mbs_minus1;
	sps->pic_height_in_map_units_minus1 = p->picture_height_in_mbs_minus1;
	if (p->seq_fields.bits.frame_mbs_only_flag)
		sps->flags |= V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY;
	if (p->seq_fields.bits.direct_8x8_inference_flag)
		sps->flags |= V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE;

	pps->weighted_bipred_idc = p->pic_fields.bits.weighted_bipred_idc;
	pps->pic_init_qp_minus26 = p->pic_init_qp_minus26;
	pps->pic_init_qs_minus26 = p->pic_init_qs_minus26;
	pps->chroma_qp_index_offset = p->chroma_qp_index_offset;
	pps->second_chroma_qp_index_offset = p->second_chroma_qp_index_offset;
	if (p->pic_fields.bits.entropy_coding_mode_flag)
		pps->flags |= V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE;
	if (p->pic_fields.bits.weighted_pred_flag)
		pps->flags |= V4L2_H264_PPS_FLAG_WEIGHTED_PRED;
	if (p->pic_fields.bits.constrained_intra_pred_flag)
		pps->flags |= V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED;
	if (p->pic_fields.bits.transform_8x8_mode_flag)
		pps->flags |= V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE;
	if (c->have_iq) {
		pps->flags |= V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT;
		memcpy(scaling->scaling_list_4x4, c->iq.ScalingList4x4,
		       sizeof(c->iq.ScalingList4x4));
		memcpy(scaling->scaling_list_8x8, c->iq.ScalingList8x8,
		       sizeof(c->iq.ScalingList8x8));
	}

	dec->nal_ref_idc = p->pic_fields.bits.reference_pic_flag;
	dec->frame_num = p->frame_num;
	dec->top_field_order_cnt = p->CurrPic.TopFieldOrderCnt;
	dec->bottom_field_order_cnt = p->CurrPic.BottomFieldOrderCnt;
	for (int i = 0; i < V4L2_H264_NUM_DPB_ENTRIES; i++) {
		const VAPictureH264 *r = &p->ReferenceFrames[i];
		struct surface *s = ref_surface(va, r);

		if (!s)
			continue;
		dec->dpb[i].reference_ts = s->ts * 1000;
		dec->dpb[i].frame_num = dec->dpb[i].pic_num = r->frame_idx;
		dec->dpb[i].fields = V4L2_H264_FRAME_REF;
		dec->dpb[i].top_field_order_cnt = r->TopFieldOrderCnt;
		dec->dpb[i].bottom_field_order_cnt = r->BottomFieldOrderCnt;
		dec->dpb[i].flags = V4L2_H264_DPB_ENTRY_FLAG_VALID |
				    V4L2_H264_DPB_ENTRY_FLAG_ACTIVE;
		if (r->flags & VA_PICTURE_H264_LONG_TERM_REFERENCE)
			dec->dpb[i].flags |= V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM;
	}
}

static void fill_refs(struct context *c, struct v4l2_h264_reference *refs,
		      const VAPictureH264 *list, unsigned int num)
{
	for (unsigned int i = 0; i < num && i < V4L2_H264_REF_LIST_LEN; i++) {
		refs[i].fields = V4L2_H264_FRAME_REF;
		for (int j = 0; j < V4L2_H264_NUM_DPB_ENTRIES; j++)
			if (c->pic.ReferenceFrames[j].picture_id == list[i].picture_id)
				refs[i].index = j;
	}
}

static void fill_slice(struct context *c, const VASliceParameterBufferH264 *p,
		       struct v4l2_ctrl_h264_slice_params *sl,
		       struct v4l2_ctrl_h264_pred_weights *pw)
{
	int type = p->slice_type % 5;

	sl->header_bit_size = p->slice_data_bit_offset;
	sl->first_mb_in_slice = p->first_mb_in_slice;
	sl->slice_type = type;
	sl->cabac_init_idc = p->cabac_init_idc;
	sl->slice_qp_delta = p->slice_qp_delta;
	sl->disable_deblocking_filter_idc = p->disable_deblocking_filter_idc;
	sl->slice_alpha_c0_offset_div2 = p->slice_alpha_c0_offset_div2;
	sl->slice_beta_offset_div2 = p->slice_beta_offset_div2;
	if (p->direct_spatial_mv_pred_flag)
		sl->flags |= V4L2_H264_SLICE_FLAG_DIRECT_SPATIAL_MV_PRED;
	if (type != V4L2_H264_SLICE_TYPE_I) {
		sl->num_ref_idx_l0_active_minus1 = p->num_ref_idx_l0_active_minus1;
		fill_refs(c, sl->ref_pic_list0, p->RefPicList0,
			  p->num_ref_idx_l0_active_minus1 + 1);
	}
	if (type == V4L2_H264_SLICE_TYPE_B) {
		sl->num_ref_idx_l1_active_minus1 = p->num_ref_idx_l1_active_minus1;
		fill_refs(c, sl->ref_pic_list1, p->RefPicList1,
			  p->num_ref_idx_l1_active_minus1 + 1);
	}

	pw->luma_log2_weight_denom = p->luma_log2_weight_denom;
	pw->chroma_log2_weight_denom = p->chroma_log2_weight_denom;
	memcpy(pw->weight_factors[0].luma_weight, p->luma_weight_l0, sizeof(p->luma_weight_l0));
	memcpy(pw->weight_factors[0].luma_offset, p->luma_offset_l0, sizeof(p->luma_offset_l0));
	memcpy(pw->weight_factors[0].chroma_weight, p->chroma_weight_l0, sizeof(p->chroma_weight_l0));
	memcpy(pw->weight_factors[0].chroma_offset, p->chroma_offset_l0, sizeof(p->chroma_offset_l0));
	memcpy(pw->weight_factors[1].luma_weight, p->luma_weight_l1, sizeof(p->luma_weight_l1));
	memcpy(pw->weight_factors[1].luma_offset, p->luma_offset_l1, sizeof(p->luma_offset_l1));
	memcpy(pw->weight_factors[1].chroma_weight, p->chroma_weight_l1, sizeof(p->chroma_weight_l1));
	memcpy(pw->weight_factors[1].chroma_offset, p->chroma_offset_l1, sizeof(p->chroma_offset_l1));
}

static bool queue_slice(struct context *c, struct v4l2_ext_control *ctrls, unsigned int num,
			const uint8_t *data, size_t size, bool last)
{
	struct v4l2_ext_controls ext = {
		.which = V4L2_CTRL_WHICH_CUR_VAL, .count = num, .controls = ctrls,
	};
	struct v4l2_buffer buf = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP, .bytesused = size,
		.flags = last ? 0 : V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF,
		.timestamp = { c->target->ts / 1000000, c->target->ts % 1000000 },
	};

	if (size > c->src.size || !wait_src(c))
		return false;
	memcpy(c->src.map, data, size);
	if (xioctl(c->video, VIDIOC_S_EXT_CTRLS, &ext) || xioctl(c->video, VIDIOC_QBUF, &buf))
		return false;
	c->src.busy = true;
	return true;
}

/* ---- VA-API ---- */

static VAStatus unsupported(void)
{
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static bool known_profile(VAProfile p)
{
	return p == VAProfileH264ConstrainedBaseline || p == VAProfileH264Main ||
	       p == VAProfileH264High;
}

static VAStatus QueryConfigProfiles(VADriverContextP va, VAProfile *list, int *num)
{
	list[0] = VAProfileH264ConstrainedBaseline;
	list[1] = VAProfileH264Main;
	list[2] = VAProfileH264High;
	*num = 3;
	return VA_STATUS_SUCCESS;
}

static VAStatus QueryConfigEntrypoints(VADriverContextP va, VAProfile profile,
				       VAEntrypoint *list, int *num)
{
	if (!known_profile(profile))
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	list[0] = VAEntrypointVLD;
	*num = 1;
	return VA_STATUS_SUCCESS;
}

static VAStatus GetConfigAttributes(VADriverContextP va, VAProfile profile, VAEntrypoint entry,
				    VAConfigAttrib *attribs, int num)
{
	for (int i = 0; i < num; i++) {
		switch (attribs[i].type) {
		case VAConfigAttribRTFormat:
			attribs[i].value = VA_RT_FORMAT_YUV420;
			break;
		case VAConfigAttribMaxPictureWidth:
			attribs[i].value = 1920;
			break;
		case VAConfigAttribMaxPictureHeight:
			attribs[i].value = 1088;
			break;
		default:
			attribs[i].value = VA_ATTRIB_NOT_SUPPORTED;
		}
	}
	return VA_STATUS_SUCCESS;
}

/* A configuration has nothing but its profile, so that is its ID. */
static VAStatus CreateConfig(VADriverContextP va, VAProfile profile, VAEntrypoint entry,
			     VAConfigAttrib *attribs, int num, VAConfigID *id)
{
	if (!known_profile(profile))
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	if (entry != VAEntrypointVLD)
		return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
	*id = profile;
	return VA_STATUS_SUCCESS;
}

static VAStatus DestroyConfig(VADriverContextP va, VAConfigID id)
{
	return VA_STATUS_SUCCESS;
}

static VAStatus QueryConfigAttributes(VADriverContextP va, VAConfigID id, VAProfile *profile,
				      VAEntrypoint *entry, VAConfigAttrib *attribs, int *num)
{
	if (!known_profile(id))
		return VA_STATUS_ERROR_INVALID_CONFIG;
	*profile = id;
	*entry = VAEntrypointVLD;
	attribs[0].type = VAConfigAttribRTFormat;
	attribs[0].value = VA_RT_FORMAT_YUV420;
	*num = 1;
	return VA_STATUS_SUCCESS;
}

static VAStatus QuerySurfaceAttributes(VADriverContextP va, VAConfigID id,
				       VASurfaceAttrib *attribs, unsigned int *num)
{
	static const struct { VASurfaceAttribType type; int value; bool settable; } known[] = {
		{ VASurfaceAttribPixelFormat, VA_FOURCC_NV12, true },
		{ VASurfaceAttribMinWidth, 16 },
		{ VASurfaceAttribMinHeight, 16 },
		{ VASurfaceAttribMaxWidth, 1920 },
		{ VASurfaceAttribMaxHeight, 1088 },
		{ VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_MEM_TYPE_VA |
			VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 },
	};
	const unsigned int count = sizeof(known) / sizeof(known[0]);

	if (attribs && *num < count) {
		*num = count;
		return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	}
	for (unsigned int i = 0; attribs && i < count; i++) {
		attribs[i].type = known[i].type;
		attribs[i].flags = VA_SURFACE_ATTRIB_GETTABLE |
				   (known[i].settable ? VA_SURFACE_ATTRIB_SETTABLE : 0);
		attribs[i].value.type = VAGenericValueTypeInteger;
		attribs[i].value.value.i = known[i].value;
	}
	*num = count;
	return VA_STATUS_SUCCESS;
}

static VAStatus DestroySurfaces(VADriverContextP va, VASurfaceID *ids, int num)
{
	LOCKED(va);
	for (int i = 0; i < num; i++) {
		struct surface *s = get(va, ids[i], SURFACE);

		if (!s)
			return VA_STATUS_ERROR_INVALID_SURFACE;
		if (s->ctx && s->ctx->target == s)
			s->ctx->target = NULL;
		release_memory(s);
		free_object(va, ids[i]);
	}
	return VA_STATUS_SUCCESS;
}

static VAStatus CreateSurfaces2(VADriverContextP va, unsigned int format, unsigned int width,
				unsigned int height, VASurfaceID *ids, unsigned int num,
				VASurfaceAttrib *attribs, unsigned int num_attribs)
{
	unsigned int i;

	if (format != VA_RT_FORMAT_YUV420)
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
	for (i = 0; i < num_attribs; i++) {
		if (attribs[i].type == VASurfaceAttribPixelFormat &&
		    attribs[i].value.value.i != VA_FOURCC_NV12)
			return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
		if (attribs[i].type == VASurfaceAttribMemoryType &&
		    attribs[i].value.value.i != VA_SURFACE_ATTRIB_MEM_TYPE_VA)
			return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
	}
	for (i = 0; i < num; i++) {
		struct surface *s;

		{
			LOCKED(va);
			s = new_object(va, SURFACE, sizeof(*s), &ids[i]);
			if (s) {
				s->width = width;
				s->height = height;
				s->dmabuf = -1;
			}
		}
		if (!s) {
			DestroySurfaces(va, ids, i);
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		}
	}
	return VA_STATUS_SUCCESS;
}

static VAStatus CreateSurfaces(VADriverContextP va, int width, int height, int format,
			       int num, VASurfaceID *ids)
{
	return CreateSurfaces2(va, format, width, height, ids, num, NULL, 0);
}

/*
 * Firefox makes a new decoder for every seek and never lets the compositor free
 * the pictures of the last one, which uses up the memory for video. So closed
 * contexts wait here with their buffers for a decoder of the same size.
 */
static struct context *parked[MAX_PARKED];	/* the one closed last is first */
static pthread_mutex_t parked_lock = PTHREAD_MUTEX_INITIALIZER;

static struct context *unpark(unsigned int width, unsigned int height)
{
	struct context *c = NULL;

	pthread_mutex_lock(&parked_lock);
	for (int i = 0; i < MAX_PARKED && !c; i++)
		if (parked[i] && parked[i]->asked_width == width &&
		    parked[i]->asked_height == height) {
			c = parked[i];
			parked[i] = NULL;
		}
	pthread_mutex_unlock(&parked_lock);
	return c;
}

/* Returns what is to be freed: nothing, or the context that waited longest. */
static struct context *park(struct context *c)
{
	pthread_mutex_lock(&parked_lock);
	for (int i = 0; i < MAX_PARKED && c; i++) {
		struct context *last = parked[i];

		parked[i] = c;
		c = last;
	}
	pthread_mutex_unlock(&parked_lock);
	return c;
}

static void free_context(struct context *c)
{
	for (unsigned int i = 0; i < c->num_dst; i++)
		if (c->dst_fd[i] >= 0)
			close(c->dst_fd[i]);
	if (c->src.map)
		munmap(c->src.map, c->src.size);
	if (c->video >= 0)
		close(c->video);
	free(c->slices);
	free(c->offsets);
	free(c->data);
	free(c);
}

static void close_context(struct context *c)
{
	bool good = c->num_dst;

	for (unsigned int i = 0; i < c->num_dst; i++)
		if (c->dst[i]) {
			if (sync_surface(c->dst[i]))
				good = false;
			c->dst[i]->ctx = NULL;
			c->dst[i] = NULL;
		}
	c->target = NULL;
	if (good && wait_src(c))
		c = park(c);
	if (c)
		free_context(c);
}

static bool open_context(struct context *c, unsigned int width, unsigned int height)
{
	struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
	struct v4l2_requestbuffers rb = {
		.count = 1, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP,
	};
	struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP };
	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	void *map;

	c->video = open_video();
	if (c->video < 0)
		return false;

	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264_SLICE;
	fmt.fmt.pix.width = width;
	fmt.fmt.pix.height = height;
	if (xioctl(c->video, VIDIOC_S_FMT, &fmt))
		return false;
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(c->video, VIDIOC_G_FMT, &fmt) || fmt.fmt.pix.width < width ||
	    fmt.fmt.pix.height < height)
		return false;
	c->width = fmt.fmt.pix.width;
	c->height = fmt.fmt.pix.height;
	c->stride = fmt.fmt.pix.bytesperline;

	if (xioctl(c->video, VIDIOC_REQBUFS, &rb) || xioctl(c->video, VIDIOC_QUERYBUF, &buf))
		return false;
	map = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, c->video, buf.m.offset);
	if (map == MAP_FAILED)
		return false;
	c->src.map = map;
	c->src.size = buf.length;
	return !xioctl(c->video, VIDIOC_STREAMON, &type);
}

static VAStatus CreateContext(VADriverContextP va, VAConfigID config, int width, int height,
			      int flag, VASurfaceID *targets, int num_targets, VAContextID *id)
{
	struct context *c, *old;

	if (!known_profile(config))
		return VA_STATUS_ERROR_INVALID_CONFIG;
	if (width < 1 || height < 1 || width > 1920 || height > 1088)
		return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
	LOCKED(va);
	c = new_object(va, CONTEXT, sizeof(*c), id);
	if (!c)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	old = unpark(width, height);
	if (old) {
		free(c);
		DRV(va)->objects[*id - 1] = old;
		return VA_STATUS_SUCCESS;
	}
	c->asked_width = width;
	c->asked_height = height;
	if (!open_context(c, width, height)) {
		DRV(va)->objects[*id - 1] = NULL;
		free_context(c);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}
	return VA_STATUS_SUCCESS;
}

static VAStatus DestroyContext(VADriverContextP va, VAContextID id)
{
	LOCKED(va);
	struct context *c = get(va, id, CONTEXT);

	if (!c)
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	DRV(va)->objects[id - 1] = NULL;
	close_context(c);
	return VA_STATUS_SUCCESS;
}

static VAStatus CreateBuffer(VADriverContextP va, VAContextID context, VABufferType type,
			     unsigned int size, unsigned int num, void *data, VABufferID *id)
{
	struct buffer *b;
	size_t total;

	if (__builtin_mul_overflow((size_t)size, num, &total) || !total)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	LOCKED(va);
	b = new_object(va, BUFFER, sizeof(*b), id);
	if (!b)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	b->va_type = type;
	b->size = size;
	b->num = num;
	b->data = calloc(1, total);
	if (!b->data) {
		free_object(va, *id);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}
	if (data)
		memcpy(b->data, data, total);
	return VA_STATUS_SUCCESS;
}

static VAStatus BufferSetNumElements(VADriverContextP va, VABufferID id, unsigned int num)
{
	LOCKED(va);
	struct buffer *b = get(va, id, BUFFER);

	if (!b)
		return VA_STATUS_ERROR_INVALID_BUFFER;
	if (num > b->num)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	b->num = num;
	return VA_STATUS_SUCCESS;
}

static VAStatus MapBuffer(VADriverContextP va, VABufferID id, void **data)
{
	LOCKED(va);
	struct buffer *b = get(va, id, BUFFER);

	if (!b)
		return VA_STATUS_ERROR_INVALID_BUFFER;
	*data = b->data;
	return VA_STATUS_SUCCESS;
}

static VAStatus UnmapBuffer(VADriverContextP va, VABufferID id)
{
	return VA_STATUS_SUCCESS;
}

static void destroy_buffer(VADriverContextP va, VABufferID id)
{
	struct buffer *b = get(va, id, BUFFER);

	if (!b)
		return;
	if (!b->borrowed)
		free(b->data);
	free_object(va, id);
}

static VAStatus DestroyBuffer(VADriverContextP va, VABufferID id)
{
	LOCKED(va);
	if (!get(va, id, BUFFER))
		return VA_STATUS_ERROR_INVALID_BUFFER;
	destroy_buffer(va, id);
	return VA_STATUS_SUCCESS;
}

static VAStatus BeginPicture(VADriverContextP va, VAContextID id, VASurfaceID target)
{
	LOCKED(va);
	struct context *c = get(va, id, CONTEXT);
	struct surface *s = get(va, target, SURFACE);
	VAStatus ret;

	if (!c)
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	if (!s)
		return VA_STATUS_ERROR_INVALID_SURFACE;
	ret = bind_surface(c, s);
	if (ret)
		return ret;
	c->target = s;
	s->ts = ++c->pictures;
	s->error = false;
	c->have_pic = c->have_iq = false;
	c->num_slices = c->num_data = 0;
	c->data_size = 0;
	return VA_STATUS_SUCCESS;
}

static VAStatus add_slices(struct context *c, const struct buffer *b)
{
	if (b->size < sizeof(*c->slices))
		return VA_STATUS_ERROR_INVALID_BUFFER;
	if (c->num_slices + b->num > c->max_slices) {
		unsigned int max = c->num_slices + b->num + 16;
		void *slices = realloc(c->slices, max * sizeof(*c->slices));
		void *offsets;

		if (!slices)
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		c->slices = slices;
		offsets = realloc(c->offsets, max * sizeof(*c->offsets));
		if (!offsets)
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		c->offsets = offsets;
		c->max_slices = max;
	}
	for (unsigned int i = 0; i < b->num; i++)
		memcpy(&c->slices[c->num_slices++], (uint8_t *)b->data + i * b->size,
		       sizeof(*c->slices));
	return VA_STATUS_SUCCESS;
}

static VAStatus add_data(struct context *c, const struct buffer *b)
{
	size_t size = (size_t)b->size * b->num;

	if (c->data_size + size > c->data_max) {
		size_t max = (c->data_size + size) * 2;
		void *data = realloc(c->data, max);

		if (!data)
			return VA_STATUS_ERROR_ALLOCATION_FAILED;
		c->data = data;
		c->data_max = max;
	}
	memcpy(c->data + c->data_size, b->data, size);
	/* It belongs to the slice parameters that came before it. */
	for (; c->num_data < c->num_slices; c->num_data++) {
		const VASliceParameterBufferH264 *p = &c->slices[c->num_data];

		if (p->slice_data_offset > size || p->slice_data_size > size - p->slice_data_offset)
			return VA_STATUS_ERROR_INVALID_BUFFER;
		c->offsets[c->num_data] = c->data_size + p->slice_data_offset;
	}
	c->data_size += size;
	return VA_STATUS_SUCCESS;
}

static VAStatus RenderPicture(VADriverContextP va, VAContextID id, VABufferID *ids, int num)
{
	LOCKED(va);
	struct context *c = get(va, id, CONTEXT);
	VAStatus ret = VA_STATUS_SUCCESS;

	if (!c || !c->target)
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	for (int i = 0; i < num && !ret; i++) {
		struct buffer *b = get(va, ids[i], BUFFER);

		if (!b)
			return VA_STATUS_ERROR_INVALID_BUFFER;
		switch (b->va_type) {
		case VAPictureParameterBufferType:
			if (b->size < sizeof(c->pic))
				return VA_STATUS_ERROR_INVALID_BUFFER;
			memcpy(&c->pic, b->data, sizeof(c->pic));
			c->have_pic = true;
			break;
		case VAIQMatrixBufferType:
			if (b->size < sizeof(c->iq))
				return VA_STATUS_ERROR_INVALID_BUFFER;
			memcpy(&c->iq, b->data, sizeof(c->iq));
			c->have_iq = true;
			break;
		case VASliceParameterBufferType:
			ret = add_slices(c, b);
			break;
		case VASliceDataBufferType:
			ret = add_data(c, b);
			break;
		default:
			break;
		}
	}
	return ret;
}

static VAStatus EndPicture(VADriverContextP va, VAContextID id)
{
	LOCKED(va);
	struct context *c = get(va, id, CONTEXT);
	struct v4l2_ctrl_h264_sps sps = {};
	struct v4l2_ctrl_h264_pps pps = {};
	struct v4l2_ctrl_h264_scaling_matrix scaling = {};
	struct v4l2_ctrl_h264_decode_params dec = {};
	struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
	VAStatus ret = VA_STATUS_SUCCESS;
	struct surface *s;

	if (!c || !c->target)
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	s = c->target;
	if (!c->have_pic || !c->num_data) {
		c->target = NULL;
		return VA_STATUS_ERROR_INVALID_BUFFER;
	}
	fill_picture(va, c, &sps, &pps, &scaling, &dec);

	buf.index = s->index;
	if (xioctl(c->video, VIDIOC_QBUF, &buf)) {
		c->target = NULL;
		return VA_STATUS_ERROR_OPERATION_FAILED;
	}
	c->dst_busy[s->index] = true;

	for (unsigned int i = 0; i < c->num_data; i++) {
		struct v4l2_ctrl_h264_slice_params sl = {};
		struct v4l2_ctrl_h264_pred_weights pw = {};
#define H264_CTRL(cid, v) { .id = V4L2_CID_STATELESS_H264_##cid, .size = sizeof(v), .ptr = &(v) }
		struct v4l2_ext_control ctrls[] = {
			H264_CTRL(SPS, sps), H264_CTRL(PPS, pps), H264_CTRL(SCALING_MATRIX, scaling),
			H264_CTRL(DECODE_PARAMS, dec), H264_CTRL(SLICE_PARAMS, sl), H264_CTRL(PRED_WEIGHTS, pw),
		};

		fill_slice(c, &c->slices[i], &sl, &pw);
		if (!queue_slice(c, ctrls, sizeof(ctrls) / sizeof(ctrls[0]),
				 c->data + c->offsets[i], c->slices[i].slice_data_size,
				 i == c->num_data - 1)) {
			/* The kernel now waits for more: take the buffers back. */
			int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

			for (unsigned int n = 0; n < c->num_dst; n++)
				if (c->dst[n] && c->dst[n] != s)
					sync_surface(c->dst[n]);
			wait_src(c);
			xioctl(c->video, VIDIOC_STREAMOFF, &type);
			memset(c->dst_busy, 0, sizeof(c->dst_busy));
			xioctl(c->video, VIDIOC_STREAMON, &type);
			ret = VA_STATUS_ERROR_DECODING_ERROR;
			break;
		}
	}
	c->target = NULL;
	return ret;
}

static VAStatus SyncSurface(VADriverContextP va, VASurfaceID id)
{
	LOCKED(va);
	struct surface *s = get(va, id, SURFACE);

	return s ? sync_surface(s) : VA_STATUS_ERROR_INVALID_SURFACE;
}

static VAStatus SyncSurface2(VADriverContextP va, VASurfaceID id, uint64_t timeout)
{
	return SyncSurface(va, id);
}

static VAStatus QuerySurfaceStatus(VADriverContextP va, VASurfaceID id, VASurfaceStatus *status)
{
	LOCKED(va);
	struct surface *s = get(va, id, SURFACE);

	if (!s)
		return VA_STATUS_ERROR_INVALID_SURFACE;
	*status = s->ctx && s->ctx->dst_busy[s->index] ? VASurfaceRendering : VASurfaceReady;
	return VA_STATUS_SUCCESS;
}

static VAStatus QueryImageFormats(VADriverContextP va, VAImageFormat *list, int *num)
{
	list[0] = (VAImageFormat){ .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST,
				   .bits_per_pixel = 12 };
	*num = 1;
	return VA_STATUS_SUCCESS;
}

/* Without data, the image gets memory of its own. */
static VAStatus create_image(VADriverContextP va, unsigned int width, unsigned int height,
			     unsigned int stride, unsigned int lines, void *data, VAImage *out)
{
	struct buffer *b;
	struct image *im;
	VAImage image = {
		.format = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST,
			    .bits_per_pixel = 12 },
		.width = width, .height = height, .data_size = stride * lines * 3 / 2,
		.num_planes = 2, .pitches = { stride, stride }, .offsets = { 0, stride * lines },
	};

	b = new_object(va, BUFFER, sizeof(*b), &image.buf);
	if (!b)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	b->va_type = VAImageBufferType;
	b->size = image.data_size;
	b->num = 1;
	b->borrowed = data;
	b->data = data ?: calloc(1, b->size);
	im = b->data ? new_object(va, IMAGE, sizeof(*im), &image.image_id) : NULL;
	if (!im) {
		destroy_buffer(va, image.buf);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}
	im->va = *out = image;
	return VA_STATUS_SUCCESS;
}

static VAStatus CreateImage(VADriverContextP va, VAImageFormat *format, int width, int height,
			    VAImage *image)
{
	if (format->fourcc != VA_FOURCC_NV12)
		return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
	if (width < 1 || height < 1 || width > 1920 || height > 1088)
		return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
	LOCKED(va);
	return create_image(va, width, height, (width + 63) & ~63, (height + 1) & ~1, NULL, image);
}

static VAStatus DeriveImage(VADriverContextP va, VASurfaceID id, VAImage *image)
{
	LOCKED(va);
	struct surface *s = get(va, id, SURFACE);
	VAStatus ret;

	if (!s)
		return VA_STATUS_ERROR_INVALID_SURFACE;
	if (!s->map)
		return VA_STATUS_ERROR_OPERATION_FAILED;	/* nothing decoded yet */
	ret = sync_surface(s);
	return ret ?: create_image(va, s->width, s->height, s->stride, s->coded_height, s->map, image);
}

static VAStatus DestroyImage(VADriverContextP va, VAImageID id)
{
	LOCKED(va);
	struct image *im = get(va, id, IMAGE);

	if (!im)
		return VA_STATUS_ERROR_INVALID_IMAGE;
	destroy_buffer(va, im->va.buf);
	free_object(va, id);
	return VA_STATUS_SUCCESS;
}

static VAStatus GetImage(VADriverContextP va, VASurfaceID id, int x, int y, unsigned int width,
			 unsigned int height, VAImageID image)
{
	LOCKED(va);
	struct surface *s = get(va, id, SURFACE);
	struct image *im = get(va, image, IMAGE);
	struct buffer *b = im ? get(va, im->va.buf, BUFFER) : NULL;
	VAStatus ret;

	if (!s)
		return VA_STATUS_ERROR_INVALID_SURFACE;
	if (!b)
		return VA_STATUS_ERROR_INVALID_IMAGE;
	if (x || y || width > im->va.width || height > im->va.height || b->borrowed ||
	    width > s->stride || height > s->coded_height)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	if (!s->map)
		return VA_STATUS_ERROR_OPERATION_FAILED;
	ret = sync_surface(s);
	if (ret)
		return ret;
	for (int p = 0; p < 2; p++)
		for (unsigned int i = 0; i < (height + p) >> p; i++)
			memcpy((uint8_t *)b->data + im->va.offsets[p] + i * im->va.pitches[p],
			       (uint8_t *)s->map + p * s->stride * s->coded_height + i * s->stride,
			       (width + p) & ~p);
	return VA_STATUS_SUCCESS;
}

static VAStatus ExportSurfaceHandle(VADriverContextP va, VASurfaceID id, uint32_t mem_type,
				    uint32_t flags, void *out)
{
	LOCKED(va);
	struct surface *s = get(va, id, SURFACE);
	VADRMPRIMESurfaceDescriptor *d = out;
	uint32_t uv;
	VAStatus ret;

	if (!s)
		return VA_STATUS_ERROR_INVALID_SURFACE;
	if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
		return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
	if (s->dmabuf < 0)
		return VA_STATUS_ERROR_OPERATION_FAILED;	/* nothing decoded yet */
	ret = sync_surface(s);
	if (ret)
		return ret;

	uv = s->stride * s->coded_height;
	memset(d, 0, sizeof(*d));
	d->fourcc = VA_FOURCC_NV12;
	d->width = s->width;
	d->height = s->height;
	d->num_objects = 1;
	d->objects[0].fd = fcntl(s->dmabuf, F_DUPFD_CLOEXEC, 0);
	d->objects[0].size = s->size;
	if (d->objects[0].fd < 0)
		return VA_STATUS_ERROR_OPERATION_FAILED;
	if (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) {
		d->num_layers = 2;
		d->layers[0].drm_format = FOURCC_R8;
		d->layers[1].drm_format = FOURCC_GR88;
		d->layers[0].num_planes = d->layers[1].num_planes = 1;
		d->layers[0].pitch[0] = d->layers[1].pitch[0] = s->stride;
		d->layers[1].offset[0] = uv;
	} else {
		d->num_layers = 1;
		d->layers[0].drm_format = FOURCC_NV12;
		d->layers[0].num_planes = 2;
		d->layers[0].pitch[0] = d->layers[0].pitch[1] = s->stride;
		d->layers[0].offset[1] = uv;
	}
	return VA_STATUS_SUCCESS;
}

static VAStatus QuerySubpictureFormats(VADriverContextP va, VAImageFormat *list,
				       unsigned int *flags, unsigned int *num)
{
	*num = 0;
	return VA_STATUS_SUCCESS;
}

static VAStatus QueryDisplayAttributes(VADriverContextP va, VADisplayAttribute *list, int *num)
{
	*num = 0;
	return VA_STATUS_SUCCESS;
}

static VAStatus Terminate(VADriverContextP va)
{
	struct driver *drv = DRV(va);

	for (int pass = 0; pass < 2; pass++)
		for (int i = 0; i < MAX_OBJECTS; i++) {
			enum type *obj = drv->objects[i];

			if (!obj)
				continue;
			if (!pass && *obj == SURFACE)
				release_memory((struct surface *)obj);
			else if (pass && *obj == CONTEXT) {
				drv->objects[i] = NULL;
				close_context((struct context *)obj);
				continue;
			} else if (pass && *obj == BUFFER && !((struct buffer *)obj)->borrowed)
				free(((struct buffer *)obj)->data);
			if (pass)
				free_object(va, i + 1);
		}
	pthread_mutex_destroy(&drv->lock);
	free(drv);
	va->pDriverData = NULL;
	return VA_STATUS_SUCCESS;
}

#define INIT_NAME_(major, minor) __vaDriverInit_##major##_##minor
#define INIT_NAME(major, minor) INIT_NAME_(major, minor)

__attribute__((visibility("default")))
VAStatus INIT_NAME(VA_MAJOR_VERSION, VA_MINOR_VERSION)(VADriverContextP va)
{
	struct VADriverVTable *t = va->vtable;
	int fd = open_video();

	if (fd < 0)
		return VA_STATUS_ERROR_UNKNOWN;
	close(fd);
	va->pDriverData = calloc(1, sizeof(struct driver));
	if (!va->pDriverData)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	pthread_mutex_init(&DRV(va)->lock, NULL);

	va->version_major = VA_MAJOR_VERSION;
	va->version_minor = VA_MINOR_VERSION;
	va->max_profiles = 3;
	va->max_entrypoints = 1;
	va->max_attributes = 8;
	va->max_image_formats = 1;
	va->max_subpic_formats = 1;
	va->max_display_attributes = 1;
	va->str_vendor = "TT01 " DRIVER;

#define SET(f) t->va##f = f
#define UNSUPPORTED(f) t->va##f = (void *)unsupported
	SET(Terminate); SET(QueryConfigProfiles); SET(QueryConfigEntrypoints);
	SET(GetConfigAttributes); SET(CreateConfig); SET(DestroyConfig);
	SET(QueryConfigAttributes); SET(QuerySurfaceAttributes);
	SET(CreateSurfaces); SET(CreateSurfaces2); SET(DestroySurfaces);
	SET(CreateContext); SET(DestroyContext);
	SET(CreateBuffer); SET(BufferSetNumElements); SET(MapBuffer); SET(UnmapBuffer);
	SET(DestroyBuffer); SET(BeginPicture); SET(RenderPicture); SET(EndPicture);
	SET(SyncSurface); SET(SyncSurface2); SET(QuerySurfaceStatus);
	SET(QueryImageFormats); SET(CreateImage); SET(DeriveImage); SET(DestroyImage);
	SET(GetImage); SET(ExportSurfaceHandle);
	SET(QuerySubpictureFormats); SET(QueryDisplayAttributes);
	UNSUPPORTED(PutSurface); UNSUPPORTED(PutImage); UNSUPPORTED(SetImagePalette);
	UNSUPPORTED(CreateSubpicture); UNSUPPORTED(DestroySubpicture);
	UNSUPPORTED(SetSubpictureImage); UNSUPPORTED(SetSubpictureChromakey);
	UNSUPPORTED(SetSubpictureGlobalAlpha); UNSUPPORTED(AssociateSubpicture);
	UNSUPPORTED(DeassociateSubpicture); UNSUPPORTED(GetDisplayAttributes);
	UNSUPPORTED(SetDisplayAttributes);
	return VA_STATUS_SUCCESS;
}
