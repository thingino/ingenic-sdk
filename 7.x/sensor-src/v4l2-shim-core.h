/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The SoC independent half of the V4L2 sensor shim: find a V4L2 sensor
 * subdev, learn its geometry, timing and gain steps from its standard
 * controls and endpoint, and turn the vendor sensor calls (exposure, gain,
 * frame rate, flip, stream) into control writes.
 *
 * It is a header of static functions: each glue file (v4l2-shim.c for the
 * tx_isp_subdev SoCs, t20/v4l2.c for the T10/T20 ISP) includes it and
 * supplies the glue to its own tx-isp sensor ABI. The includer defines
 * shim_log2_q16() and shim_exp2_q10() first (the ISP's own fixed point math
 * where it exports one, so the log2 gain the ISP asks for and the one handed
 * back agree).
 *
 *   exposure   V4L2_CID_EXPOSURE        lines
 *   gain       V4L2_CID_ANALOGUE_GAIN   linear Q10, the driver rounds down
 *   frame rate V4L2_CID_VBLANK
 *   geometry   pad format, HBLANK, PIXEL_RATE, the endpoint
 *
 * There is no per-sensor data here. The ISP speaks log2 Q16 gain and carries
 * an integer "sensor gain" token to the sensor; the table mapping one to the
 * other is discovered from the gain control once, at bind time.
 */

#ifndef V4L2_SHIM_CORE_H
#define V4L2_SHIM_CORE_H

#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/units.h>
#include <linux/version.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

/* The sensor driver's button that starts the frame sync of a master (os02n10) */
#define SHIM_CID_FRAME_SYNC_START	(V4L2_CID_USER_BASE | 0x1f00)

#define SHIM_MAX_GAINS			512
#define SHIM_GAIN_SWEEP_STEPS_PER_OCTAVE 64

struct shim_core {
	struct i2c_client *client;
	struct v4l2_subdev *vsd;
	struct module *owner;	/* the V4L2 sensor driver, pinned while bound */

	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hflip;	/* optional */
	struct v4l2_ctrl *vflip;	/* optional */
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *fsync_start;	/* optional: the master of a synchronised pair */

	struct v4l2_fwnode_endpoint ep;

	u32 force_code;		/* 0, or the bus code to ask the driver for before reading the format */
	unsigned int gain_db;	/* 0: the gain control is linear Q10; else its unit in 0.01 dB */
	unsigned int n_gains;
	u32 gain_raw[SHIM_MAX_GAINS];
	u32 gain_q10[SHIM_MAX_GAINS];
	u32 gain_log2[SHIM_MAX_GAINS];

	/* the active format */
	u32 width, height, code;

	/* timing derived from the controls by shim_core_refresh() */
	u32 hts, vts;
	u32 fps;		/* num << 16 | den, as the ISP keeps it */
	u32 fps_max;		/* the same at the smallest vblank */
	u32 one_line_us;
	u32 min_it, max_it;

	bool streaming;
};

struct shim_match {
	int adapter_nr;		/* -1: any */
	unsigned short addr;	/* 0: any */
	struct i2c_client *skip; /* a client an earlier instance has */
	struct device *found;	/* the best candidate so far, referenced */
	u32 found_id;		/* its endpoint id */
};

static bool shim_has_endpoint(struct device *dev)
{
	struct fwnode_handle *h;

	h = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), 0, 0,
					    FWNODE_GRAPH_ENDPOINT_NEXT |
					    FWNODE_GRAPH_DEVICE_DISABLED);
	fwnode_handle_put(h);

	return !!h;
}

/* The slot the board gives the sensor: the reg of its endpoint, 0 when it has none */
static u32 shim_endpoint_id(struct device *dev)
{
	struct fwnode_handle *h;
	u32 id = 0;

	h = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), 0, 0,
					    FWNODE_GRAPH_ENDPOINT_NEXT |
					    FWNODE_GRAPH_DEVICE_DISABLED);
	if (h)
		fwnode_property_read_u32(h, "reg", &id);
	fwnode_handle_put(h);

	return id;
}

/*
 * The client to bind: the one at adapter_nr/addr, and where either is left
 * open the first that the device tree gives a sensor endpoint, in the order
 * of the endpoints' reg (then of the I2C buses): the ISP's first sensor
 * belongs to the board, not to the numbering of its buses. skip is the
 * client of an instance that is already bound.
 */
static int shim_client_match(struct device *dev, void *data)
{
	struct shim_match *m = data;
	struct i2c_client *c = i2c_verify_client(dev);
	struct i2c_client *best;
	u32 id;

	if (!c || c == m->skip)
		return 0;
	if (m->adapter_nr >= 0 && c->adapter->nr != m->adapter_nr)
		return 0;
	if (m->addr ? c->addr != m->addr : !shim_has_endpoint(dev))
		return 0;

	id = shim_endpoint_id(dev);
	best = m->found ? i2c_verify_client(m->found) : NULL;
	if (best && (m->found_id < id ||
		     (m->found_id == id &&
		      (best->adapter->nr < c->adapter->nr ||
		       (best->adapter->nr == c->adapter->nr && best->addr <= c->addr)))))
		return 0;
	if (m->found)
		put_device(m->found);
	m->found = get_device(dev);
	m->found_id = id;

	return 0;
}

/*
 * Ask the gain control which gains the sensor really has: request values on
 * a log scale and keep every distinct value it hands back. The driver rounds
 * a set down to a step, so the control's value after the set is the step.
 */
static int shim_core_discover_gains(struct shim_core *c)
{
	struct v4l2_ctrl *g = c->gain;
	u32 last = 0;
	unsigned int i;

	if (c->gain_db) {
		/* a control in dB steps: every value is a step, 6.02 dB an octave */
		s32 raw;

		for (raw = g->minimum; raw <= g->maximum && c->n_gains < SHIM_MAX_GAINS; raw++) {
			u32 q10 = shim_exp2_q10(div_u64((u64)(raw - g->minimum) * c->gain_db * 65536000ULL,
							602060));

			if (q10 == last)
				continue;
			c->gain_raw[c->n_gains] = raw;
			c->gain_q10[c->n_gains] = q10;
			c->gain_log2[c->n_gains] = shim_log2_q16(q10);
			c->n_gains++;
			last = q10;
		}
		return c->n_gains ? 0 : -ENODEV;
	}

	for (i = 0; c->n_gains < SHIM_MAX_GAINS; i++) {
		u32 req = shim_exp2_q10(i * (65536 / SHIM_GAIN_SWEEP_STEPS_PER_OCTAVE));
		u32 got;

		req = clamp_t(u32, req, g->minimum, g->maximum);
		if (v4l2_ctrl_s_ctrl(g, req))
			return -EIO;
		got = v4l2_ctrl_g_ctrl(g);
		if (got != last) {
			c->gain_raw[c->n_gains] = got;
			c->gain_q10[c->n_gains] = got;
			c->gain_log2[c->n_gains] = shim_log2_q16(got);
			c->n_gains++;
			last = got;
		}
		if (req >= g->maximum)
			break;
	}
	v4l2_ctrl_s_ctrl(g, g->default_value);

	return c->n_gains ? 0 : -ENODEV;
}

/* The largest step not above the ISP's request */
static unsigned int shim_core_gain_token(struct shim_core *c, u32 isp_gain)
{
	unsigned int i;

	for (i = c->n_gains - 1; i > 0; i--)
		if (c->gain_log2[i] <= isp_gain)
			break;

	return i;
}

/* 7.4 added the client info argument to the pad ops (7eef49c16461, v7.4-rc1) */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
#define shim_core_set_fmt(sd, st, fmt)	(sd)->ops->pad->set_fmt(sd, NULL, st, fmt)
#else
#define shim_core_set_fmt(sd, st, fmt)	(sd)->ops->pad->set_fmt(sd, st, fmt)
#endif

static int shim_core_read_format(struct shim_core *c)
{
	struct v4l2_subdev_format fmt = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	int ret;

	if (c->force_code && c->vsd->ops->pad && c->vsd->ops->pad->set_fmt) {
		struct v4l2_subdev_state *st = v4l2_subdev_lock_and_get_active_state(c->vsd);

		if (st) {
			/* the state lock is held: read the format from the state itself */
			fmt.format = *v4l2_subdev_state_get_format(st, 0);
			fmt.format.code = c->force_code;
			shim_core_set_fmt(c->vsd, st, &fmt);
			v4l2_subdev_unlock_state(st);
		}
		memset(&fmt, 0, sizeof(fmt));
		fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
	}

	ret = v4l2_subdev_call_state_active(c->vsd, pad, get_fmt, &fmt);
	if (ret)
		return ret;

	c->width = fmt.format.width;
	c->height = fmt.format.height;
	c->code = fmt.format.code;

	return 0;
}

/* pixel clock in Hz */
static u64 shim_core_pclk(struct shim_core *c)
{
	return v4l2_ctrl_g_ctrl_int64(c->pixel_rate);
}

/* Recompute the timing fields from the controls (after any vblank change) */
static void shim_core_refresh(struct shim_core *c)
{
	u64 pclk = shim_core_pclk(c);

	c->hts = c->width + v4l2_ctrl_g_ctrl(c->hblank);
	c->vts = c->height + v4l2_ctrl_g_ctrl(c->vblank);
	c->min_it = c->exposure->minimum;
	c->max_it = c->exposure->maximum;
	/* nearest, not down: 20.8 us is not 20 */
	c->one_line_us = DIV_ROUND_CLOSEST_ULL((u64)c->hts * USEC_PER_SEC, pclk);
	c->fps = DIV_ROUND_CLOSEST_ULL(pclk, (u64)c->hts * c->vts) << 16 | 1;
	c->fps_max = DIV_ROUND_CLOSEST_ULL(pclk, (u64)c->hts *
					   (c->height + c->vblank->minimum)) << 16 | 1;
}

static int shim_core_set_gain(struct shim_core *c, unsigned int token)
{
	return v4l2_ctrl_s_ctrl(c->gain, c->gain_raw[min(token, c->n_gains - 1)]);
}

/* The vendor "expo" word: exposure lines in the low 16 bits, gain token above */
static int __maybe_unused shim_core_set_expo(struct shim_core *c, int value)
{
	int ret;

	ret = v4l2_ctrl_s_ctrl(c->exposure, value & 0xffff);
	if (ret)
		return ret;

	/* Token 0 is the unity entry, not "no change": always write it */
	return shim_core_set_gain(c, (value >> 16) & 0xffff);
}

/* fps is num << 16 | den; the caller syncs the ISP afterwards */
static int shim_core_set_fps(struct shim_core *c, int fps)
{
	u32 num = fps >> 16, den = fps & 0xffff;
	int ret;

	if (!num || !den || !c->hts)
		return -EINVAL;

	/* the control clamps to its range: a rate the sensor cannot reach is the nearest it can */
	ret = v4l2_ctrl_s_ctrl(c->vblank,
			       div64_u64(shim_core_pclk(c) * den, (u64)c->hts * num) - c->height);
	if (ret)
		return ret;

	shim_core_refresh(c);

	return 0;
}

/* Either flip control may be missing: the vendor drivers have no more than vflip */
static int __maybe_unused shim_core_set_flip(struct shim_core *c, int hflip, int vflip)
{
	int ret = 0;

	if (c->hflip && c->hflip->cur.val != !!hflip)
		ret = v4l2_ctrl_s_ctrl(c->hflip, !!hflip);
	if (!ret && c->vflip && c->vflip->cur.val != !!vflip)
		ret = v4l2_ctrl_s_ctrl(c->vflip, !!vflip);

	return ret;
}

static int shim_core_s_stream(struct shim_core *c, int enable)
{
	int ret;

	if (!!enable == c->streaming)
		return 0;

	ret = v4l2_subdev_call(c->vsd, video, s_stream, !!enable);
	if (!ret)
		c->streaming = !!enable;

	return ret;
}

/*
 * Find the client (see shim_client_match), make sure its V4L2 driver is
 * bound and pinned, take its subdev and controls, parse its endpoint (CSI-2
 * or parallel, as the node says), read the format and the gain steps. On
 * success the client's device reference and its driver module are held.
 */
static int shim_core_bind(struct shim_core *c, int adapter_nr, unsigned short addr,
			  struct i2c_client *skip)
{
	struct shim_match m = { adapter_nr, addr, skip };
	struct v4l2_ctrl_handler *hdl;
	struct fwnode_handle *h;
	struct device *dev;
	int ret;

	bus_for_each_dev(&i2c_bus_type, NULL, &m, shim_client_match);
	dev = m.found;
	if (!dev) {
		pr_err("sensor_v4l2: no V4L2 sensor client on i2c-%d (addr 0x%x) in the device tree\n",
		       adapter_nr, addr);
		return -ENODEV;
	}
	c->client = i2c_verify_client(dev);

	/* the V4L2 driver is a module of its own: load and bind it if nothing has */
	if (!dev->driver && dev->of_node) {
		of_request_module(dev->of_node);
		if (device_attach(dev) < 0)
			pr_warn("sensor_v4l2: %s: binding its driver failed\n", dev_name(dev));
	}
	c->vsd = i2c_get_clientdata(c->client);
	if (!dev->driver || !c->vsd || !c->vsd->ctrl_handler ||
	    !try_module_get(dev->driver->owner)) {
		pr_err("sensor_v4l2: %s has no V4L2 sensor driver bound\n", dev_name(dev));
		ret = -ENODEV;
		goto err_put;
	}
	c->owner = dev->driver->owner;
	hdl = c->vsd->ctrl_handler;

	c->exposure = v4l2_ctrl_find(hdl, V4L2_CID_EXPOSURE);
	c->gain = v4l2_ctrl_find(hdl, V4L2_CID_ANALOGUE_GAIN);
	c->hblank = v4l2_ctrl_find(hdl, V4L2_CID_HBLANK);
	c->vblank = v4l2_ctrl_find(hdl, V4L2_CID_VBLANK);
	c->hflip = v4l2_ctrl_find(hdl, V4L2_CID_HFLIP);
	c->vflip = v4l2_ctrl_find(hdl, V4L2_CID_VFLIP);
	c->pixel_rate = v4l2_ctrl_find(hdl, V4L2_CID_PIXEL_RATE);
	c->fsync_start = v4l2_ctrl_find(hdl, SHIM_CID_FRAME_SYNC_START);
	if (!c->exposure || !c->gain || !c->hblank || !c->vblank || !c->pixel_rate) {
		pr_err("sensor_v4l2: %s lacks a control the ISP needs\n", dev_name(dev));
		ret = -ENODEV;
		goto err_mod;
	}

	/* No V4L2 host: the node has no remote-endpoint, so look past that */
	h = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), 0, 0,
					    FWNODE_GRAPH_ENDPOINT_NEXT |
					    FWNODE_GRAPH_DEVICE_DISABLED);
	if (!h) {
		pr_err("sensor_v4l2: no endpoint on %s\n", dev_name(dev));
		ret = -ENODEV;
		goto err_mod;
	}
	c->ep.bus_type = V4L2_MBUS_UNKNOWN;
	ret = v4l2_fwnode_endpoint_alloc_parse(h, &c->ep);
	fwnode_handle_put(h);
	if (ret) {
		pr_err("sensor_v4l2: bad endpoint on %s: %d\n", dev_name(dev), ret);
		goto err_mod;
	}

	ret = shim_core_read_format(c);
	if (ret)
		goto err_ep;

	ret = shim_core_discover_gains(c);
	if (ret)
		goto err_ep;

	shim_core_refresh(c);

	return 0;

err_ep:
	v4l2_fwnode_endpoint_free(&c->ep);
err_mod:
	module_put(c->owner);
err_put:
	put_device(dev);
	return ret;
}

static void shim_core_unbind(struct shim_core *c)
{
	/* The ISP normally stopped it already; never leave a sensor clocking frames */
	shim_core_s_stream(c, false);
	v4l2_fwnode_endpoint_free(&c->ep);
	module_put(c->owner);
	put_device(&c->client->dev);
}

#endif /* V4L2_SHIM_CORE_H */
