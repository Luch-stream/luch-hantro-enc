// SPDX-License-Identifier: GPL-2.0
/*
 * venc-test: drives the stateful H.264 encoder node (V4L2_PIX_FMT_H264,
 * "rockchip,rk3399-vpu-enc-h264") the way dev-encoder.rst says and checks
 * what comes back:
 *   - every CAPTURE buffer carries the timestamp of its OUTPUT buffer;
 *   - V4L2_BUF_FLAG_KEYFRAME is on IDR frames and only on them, and they
 *     have SPS and PPS in front (or the first buffer is SPS/PPS alone with
 *     -m separate);
 *   - IDRs come every -g frames and on the frame -k forces;
 *   - V4L2_ENC_CMD_STOP drains: the last buffer has V4L2_BUF_FLAG_LAST and
 *     V4L2_EVENT_EOS arrives; V4L2_ENC_CMD_START goes on after it.
 *
 * gcc -O2 -o venc-test tools/venc-test.c
 * ./venc-test [-d /dev/videoN] [-i in.nv12] -o out.h264 -w W -h H -n N
 *             [-b bitrate] [-r fps] [-g gop] [-k frame] [-q depth]
 *             [-m joined|separate] [-p cb|main|high] [-x crop_w:crop_h]
 * Without -i the input is a moving pattern. Exit status 0 when every check
 * passes; the last line says what was measured.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define NBUF 4

static int fails;

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "venc-test: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(2);
}

static void fail(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "FAIL: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	fails++;
}

static void xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	if (ioctl(fd, req, arg) < 0)
		die("%s: %s", what, strerror(errno));
}

static int set_ctrl(int fd, uint32_t id, int32_t val)
{
	struct v4l2_ext_control c = { .id = id, .value = val };
	struct v4l2_ext_controls cs = {
		.which = V4L2_CTRL_WHICH_CUR_VAL, .count = 1, .controls = &c,
	};

	return ioctl(fd, VIDIOC_S_EXT_CTRLS, &cs);
}

static int find_dev(void)
{
	char path[64], name[64];
	int i;

	for (i = 0; i < 64; i++) {
		FILE *f;

		snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", i);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) &&
		    !strncmp(name, "rockchip,rk3399-vpu-enc-h264", 28)) {
			fclose(f);
			snprintf(path, sizeof(path), "/dev/video%d", i);
			return open(path, O_RDWR | O_NONBLOCK);
		}
		fclose(f);
	}
	return -1;
}

struct map {
	void *p[2];
	size_t len[2];
};

/* NAL unit types in an Annex B buffer, as a bit mask. */
static unsigned nal_types(const uint8_t *b, size_t n)
{
	unsigned mask = 0;
	size_t i;

	for (i = 0; i + 3 < n; i++)
		if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
			mask |= 1u << (b[i + 3] & 0x1f);
			i += 3;
		}
	return mask;
}

static void pattern(uint8_t *y, uint8_t *uv, unsigned w, unsigned h,
		    unsigned bpl, unsigned f)
{
	unsigned x, r;

	for (r = 0; r < h; r++)
		for (x = 0; x < w; x++)
			y[r * bpl + x] = (uint8_t)((x + 3 * f) ^ (r + f) ^
						   ((x / 32 + r / 32 + f / 8) & 1 ? 0x40 : 0));
	for (r = 0; r < h / 2; r++)
		for (x = 0; x < w / 2; x++) {
			uv[r * bpl + 2 * x] = (uint8_t)(128 + 60 * ((x + f) % 64 < 32));
			uv[r * bpl + 2 * x + 1] = (uint8_t)(r * 255 / (h / 2));
		}
}

int main(int argc, char **argv)
{
	const char *in = NULL, *out = NULL, *dev = NULL, *mode = "joined";
	const char *profile = "cb";
	unsigned w = 1280, h = 720, n = 60, fps = 30, gop = 0, depth = 1;
	unsigned crop_w = 0, crop_h = 0;
	long bitrate = 0, force = -1;
	struct map src[NBUF], dst[NBUF];
	struct v4l2_format fmt;
	struct v4l2_requestbuffers rb;
	struct v4l2_plane planes[2];
	struct v4l2_buffer buf;
	struct v4l2_streamparm parm;
	struct v4l2_event_subscription sub;
	struct v4l2_encoder_cmd cmd;
	unsigned queued = 0, done_out = 0, got = 0, keys = 0, headers_only = 0;
	unsigned last_key = 0, ybpl, frames_seen = 0, i;
	int fd, opt, type, separate, seen_last = 0, seen_eos = 0;
	uint8_t *frame = NULL;
	size_t fsize;
	long long total = 0;
	FILE *fin = NULL, *fout;
	char keylist[4096] = "";

	while ((opt = getopt(argc, argv, "d:i:o:w:h:n:b:r:g:k:q:m:p:x:")) != -1) {
		switch (opt) {
		case 'd': dev = optarg; break;
		case 'i': in = optarg; break;
		case 'o': out = optarg; break;
		case 'w': w = atoi(optarg); break;
		case 'h': h = atoi(optarg); break;
		case 'n': n = atoi(optarg); break;
		case 'b': bitrate = atol(optarg); break;
		case 'r': fps = atoi(optarg); break;
		case 'g': gop = atoi(optarg); break;
		case 'k': force = atol(optarg); break;
		case 'q': depth = atoi(optarg); break;
		case 'm': mode = optarg; break;
		case 'p': profile = optarg; break;
		case 'x':
			if (sscanf(optarg, "%u:%u", &crop_w, &crop_h) != 2)
				die("-x W:H");
			break;
		default: die("bad option");
		}
	}
	if (!out)
		die("usage: %s [-d DEV] [-i in.nv12] -o out.h264 [-w W -h H -n N -b BPS -r FPS -g GOP -k FRAME -q DEPTH -m joined|separate -p cb|main|high -x CW:CH]", argv[0]);
	if (depth < 1 || depth > NBUF)
		die("-q 1..%d", NBUF);
	separate = !strcmp(mode, "separate");

	fd = dev ? open(dev, O_RDWR | O_NONBLOCK) : find_dev();
	if (fd < 0)
		die("no stateful H.264 encoder node (module 0.6 loaded?)");

	/* Initialization, in the order of dev-encoder.rst. */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
	xioctl(fd, VIDIOC_S_FMT, &fmt, "S_FMT capture");
	if (fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_H264)
		die("CAPTURE is not H264");

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	fmt.fmt.pix_mp.width = w;
	fmt.fmt.pix_mp.height = h;
	fmt.fmt.pix_mp.colorspace = V4L2_COLORSPACE_REC709;
	xioctl(fd, VIDIOC_S_FMT, &fmt, "S_FMT output");
	if (fmt.fmt.pix_mp.width != w || fmt.fmt.pix_mp.height != h ||
	    fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12)
		die("OUTPUT format %ux%u not taken (got %ux%u)", w, h,
		    fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height);
	ybpl = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;

	memset(&parm, 0, sizeof(parm));
	parm.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	parm.parm.output.timeperframe.numerator = 1;
	parm.parm.output.timeperframe.denominator = fps;
	xioctl(fd, VIDIOC_S_PARM, &parm, "S_PARM");

	if (crop_w) {
		struct v4l2_selection sel = {
			.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
			.target = V4L2_SEL_TGT_CROP,
			.r = { 0, 0, crop_w, crop_h },
		};

		xioctl(fd, VIDIOC_S_SELECTION, &sel, "S_SELECTION");
		if (sel.r.width != crop_w || sel.r.height != crop_h)
			die("crop %ux%u not taken (got %ux%u)", crop_w, crop_h,
			    sel.r.width, sel.r.height);
	}

	if (bitrate && set_ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE, bitrate))
		die("bitrate: %s", strerror(errno));
	if (set_ctrl(fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, gop))
		die("gop: %s", strerror(errno));
	if (set_ctrl(fd, V4L2_CID_MPEG_VIDEO_HEADER_MODE,
		     separate ? V4L2_MPEG_VIDEO_HEADER_MODE_SEPARATE :
		     V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME))
		die("header mode: %s", strerror(errno));
	if (set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE,
		     !strcmp(profile, "high") ? V4L2_MPEG_VIDEO_H264_PROFILE_HIGH :
		     !strcmp(profile, "main") ? V4L2_MPEG_VIDEO_H264_PROFILE_MAIN :
		     V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE))
		die("profile: %s", strerror(errno));

	memset(&sub, 0, sizeof(sub));
	sub.type = V4L2_EVENT_EOS;
	xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub, "SUBSCRIBE_EVENT EOS");

	for (type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE; ;
	     type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
		struct map *m = type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ? dst : src;

		memset(&rb, 0, sizeof(rb));
		rb.count = NBUF;
		rb.type = type;
		rb.memory = V4L2_MEMORY_MMAP;
		xioctl(fd, VIDIOC_REQBUFS, &rb, "REQBUFS");
		if (rb.count < NBUF)
			die("%u buffers", rb.count);
		for (i = 0; i < NBUF; i++) {
			unsigned p;

			memset(&buf, 0, sizeof(buf));
			buf.type = type;
			buf.memory = V4L2_MEMORY_MMAP;
			buf.index = i;
			buf.m.planes = planes;
			buf.length = 2;
			xioctl(fd, VIDIOC_QUERYBUF, &buf, "QUERYBUF");
			memset(&m[i], 0, sizeof(m[i]));
			for (p = 0; p < buf.length; p++) {
				m[i].len[p] = planes[p].length;
				m[i].p[p] = mmap(NULL, planes[p].length,
						 PROT_READ | PROT_WRITE, MAP_SHARED,
						 fd, planes[p].m.mem_offset);
				if (m[i].p[p] == MAP_FAILED)
					die("mmap: %s", strerror(errno));
			}
		}
		if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
			break;
	}

	fsize = (size_t)w * h * 3 / 2;
	if (in) {
		fin = fopen(in, "rb");
		if (!fin)
			die("cannot open %s", in);
		frame = malloc(fsize);
	}
	fout = fopen(out, "wb");
	if (!fout)
		die("cannot open %s", out);

	for (i = 0; i < NBUF; i++) {
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		buf.m.planes = planes;
		buf.length = 1;
		xioctl(fd, VIDIOC_QBUF, &buf, "QBUF capture");
	}
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	xioctl(fd, VIDIOC_STREAMON, &type, "STREAMON output");
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	xioctl(fd, VIDIOC_STREAMON, &type, "STREAMON capture");

	while (!seen_last) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT | POLLPRI };

		/* Keep up to @depth frames in the encoder. */
		while (queued < n && queued - got + headers_only < depth &&
		       queued - done_out < NBUF) {
			unsigned idx = queued % NBUF;
			uint8_t *y = src[idx].p[0];

			if (fin) {
				unsigned r;

				if (fread(frame, 1, fsize, fin) != fsize) {
					rewind(fin);
					if (fread(frame, 1, fsize, fin) != fsize)
						die("short input");
				}
				for (r = 0; r < h; r++)
					memcpy(y + (size_t)r * ybpl, frame + (size_t)r * w, w);
				for (r = 0; r < h / 2; r++)
					memcpy(y + (size_t)ybpl * h + (size_t)r * ybpl,
					       frame + (size_t)w * h + (size_t)r * w, w);
			} else {
				pattern(y, y + (size_t)ybpl * h, w, h, ybpl, queued);
			}
			if ((long)queued == force &&
			    set_ctrl(fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1))
				die("force key frame: %s", strerror(errno));
			memset(&buf, 0, sizeof(buf));
			buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
			buf.memory = V4L2_MEMORY_MMAP;
			buf.index = idx;
			buf.m.planes = planes;
			buf.length = 1;
			planes[0].bytesused = src[idx].len[0];
			buf.timestamp.tv_sec = queued / 1000;
			buf.timestamp.tv_usec = (queued % 1000) * 1000 + 7;
			xioctl(fd, VIDIOC_QBUF, &buf, "QBUF output");
			queued++;
			if (queued == n) {
				/* Drain. */
				memset(&cmd, 0, sizeof(cmd));
				cmd.cmd = V4L2_ENC_CMD_STOP;
				xioctl(fd, VIDIOC_ENCODER_CMD, &cmd, "ENCODER_CMD STOP");
			}
		}

		if (poll(&pfd, 1, 3000) <= 0)
			die("timeout: %u queued, %u coded", queued, got);

		if (pfd.revents & POLLPRI) {
			struct v4l2_event ev;

			while (!ioctl(fd, VIDIOC_DQEVENT, &ev))
				if (ev.type == V4L2_EVENT_EOS)
					seen_eos = 1;
		}

		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.m.planes = planes;
		buf.length = 1;
		while (!ioctl(fd, VIDIOC_DQBUF, &buf))
			done_out++;

		for (;;) {
			unsigned types, used;
			long frame_no;
			int key;

			memset(&buf, 0, sizeof(buf));
			buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
			buf.memory = V4L2_MEMORY_MMAP;
			buf.m.planes = planes;
			buf.length = 1;
			if (ioctl(fd, VIDIOC_DQBUF, &buf))
				break;
			used = planes[0].bytesused;
			if (buf.flags & V4L2_BUF_FLAG_LAST)
				seen_last = 1;
			if (buf.flags & V4L2_BUF_FLAG_ERROR)
				fail("CAPTURE buffer %u: error flag", buf.sequence);
			if (used > dst[buf.index].len[0])
				fail("bytesused %u > buffer %zu", used, dst[buf.index].len[0]);
			types = nal_types(dst[buf.index].p[0], used);
			key = !!(buf.flags & V4L2_BUF_FLAG_KEYFRAME);
			frame_no = buf.timestamp.tv_sec * 1000 + buf.timestamp.tv_usec / 1000;
			if (used && buf.timestamp.tv_usec % 1000 != 7)
				fail("timestamp %ld.%06ld not one of ours",
				     (long)buf.timestamp.tv_sec, (long)buf.timestamp.tv_usec);

			if (used && !(types & ((1 << 1) | (1 << 5)))) {
				/* SPS/PPS alone. */
				if (!separate || frames_seen || headers_only)
					fail("a buffer without a slice (NAL mask %#x)", types);
				if (!(types & (1 << 7)) || !(types & (1 << 8)))
					fail("header buffer without SPS and PPS");
				if (frame_no != 0)
					fail("header buffer timestamp is frame %ld", frame_no);
				headers_only++;
			} else if (used) {
				if (frame_no != (long)frames_seen)
					fail("frame %u came back with the timestamp of %ld",
					     frames_seen, frame_no);
				if (key != !!(types & (1 << 5)))
					fail("frame %u: KEYFRAME flag %d, IDR slice %d",
					     frames_seen, key, !!(types & (1 << 5)));
				if (key) {
					int want_hdr = !separate || frames_seen;

					if (want_hdr && (!(types & (1 << 7)) || !(types & (1 << 8))))
						fail("IDR %u without SPS/PPS", frames_seen);
					if (keys && gop && frames_seen - last_key != gop &&
					    (long)frames_seen != force)
						fail("IDR %u: %u frames after the last, GOP %u",
						     frames_seen, frames_seen - last_key, gop);
					keys++;
					last_key = frames_seen;
					if (strlen(keylist) < sizeof(keylist) - 16)
						sprintf(keylist + strlen(keylist), "%s%u",
							keys > 1 ? "," : "", frames_seen);
				} else if (gop && frames_seen - last_key >= gop) {
					fail("frame %u: no IDR %u frames after the last, GOP %u",
					     frames_seen, frames_seen - last_key, gop);
				}
				if (!key && (long)frames_seen == force && depth == 1)
					fail("forced key frame %ld is not an IDR", force);
				frames_seen++;
				total += used;
			}
			if (used)
				fwrite(dst[buf.index].p[0], 1, used, fout);
			got++;
			if (!seen_last)
				xioctl(fd, VIDIOC_QBUF, &buf, "QBUF capture");
		}
	}

	/* The EOS event comes with the last buffer. */
	for (i = 0; i < 10 && !seen_eos; i++) {
		struct v4l2_event ev;

		if (!ioctl(fd, VIDIOC_DQEVENT, &ev) && ev.type == V4L2_EVENT_EOS)
			seen_eos = 1;
		else
			usleep(10000);
	}
	if (!seen_eos)
		fail("no V4L2_EVENT_EOS after the drain");
	if (frames_seen != n)
		fail("%u frames in, %u out", n, frames_seen);
	if (separate && headers_only != 1)
		fail("separate header mode: %u header buffers", headers_only);

	/* After the drain, V4L2_ENC_CMD_START goes on encoding. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.cmd = V4L2_ENC_CMD_START;
	xioctl(fd, VIDIOC_ENCODER_CMD, &cmd, "ENCODER_CMD START");

	fclose(fout);
	printf("%s: %ux%u", fails ? "FAIL" : "OK", w, h);
	if (crop_w)
		printf(" crop %ux%u", crop_w, crop_h);
	printf(" %s %s, %u frames, IDRs at %s, %lld bytes, %.0f kbit/s at %u fps\n",
	       profile, mode, frames_seen, keylist, total,
	       frames_seen ? total * 8.0 * fps / frames_seen / 1000 : 0, fps);
	if (bitrate)
		printf("bitrate: asked %ld kbit/s, got %.0f kbit/s (%.0f%%)\n",
		       bitrate / 1000, total * 8.0 * fps / frames_seen / 1000,
		       total * 8.0 * fps / frames_seen * 100 / bitrate);
	return fails ? 1 : 0;
}
