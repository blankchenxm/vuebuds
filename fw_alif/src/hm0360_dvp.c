/*
 * Thin video endpoint for the Alif CPI (LP-CAM) driver: the HM0360 on the 8-bit parallel port.
 *
 * The CPI driver needs a "sensor" device behind its input port; it only calls set_format /
 * get_format / get_caps / set_stream on it. The sensor itself is configured by cam.c with our own
 * register tables (fw/sensors/hm0360), after cam.c has started the MCLK (the HM0360 does not answer
 * I2C without it, and the CPI driver does not drive XVCLK on the parallel interface). So init()
 * here touches nothing; set_stream() only writes MODE_SELECT.
 */
#define DT_DRV_COMPAT vuebuds_hm0360_dvp

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/video.h>
#include <zephyr/logging/log.h>

#include "cam.h"

LOG_MODULE_REGISTER(hm0360_dvp, LOG_LEVEL_INF);

#define REG_MODE_SELECT 0x0100
#define MODE_SLEEP      0x00
#define MODE_STREAMING  0x01  // continuous, I2C triggered

struct dvp_data {
	struct video_format fmt;
};

/* Any 8-bit grey size: the sensor geometry comes from cam.c's tables, and cam.c may give the CPI a wider
 * line than the image (0xE4) while trying output settings. */
static const struct video_format_cap caps_list[] = {
	{.pixelformat = VIDEO_PIX_FMT_GREY, .width_min = 16, .width_max = 1024, .height_min = 16,
	 .height_max = 640, .width_step = 1, .height_step = 1},
	{0},
};

static int dvp_set_format(const struct device *dev, enum video_endpoint_id ep, struct video_format *fmt)
{
	struct dvp_data *d = dev->data;

	if (fmt->pixelformat != VIDEO_PIX_FMT_GREY) {
		return -ENOTSUP;
	}
	d->fmt = *fmt;
	return 0;
}

static int dvp_get_format(const struct device *dev, enum video_endpoint_id ep, struct video_format *fmt)
{
	struct dvp_data *d = dev->data;

	*fmt = d->fmt;
	return 0;
}

static int dvp_get_caps(const struct device *dev, enum video_endpoint_id ep, struct video_caps *caps)
{
	caps->format_caps = caps_list;
	caps->min_vbuf_count = 1;
	return 0;
}

static int dvp_set_stream(const struct device *dev, bool enable)
{
	if (camDvpPassive) {
		return 0;
	}
	return camRegWrite(REG_MODE_SELECT, enable ? MODE_STREAMING : MODE_SLEEP);
}

static DEVICE_API(video, dvp_api) = {
	.set_format = dvp_set_format,
	.get_format = dvp_get_format,
	.get_caps = dvp_get_caps,
	.set_stream = dvp_set_stream,
};

static int dvp_init(const struct device *dev)
{
	struct dvp_data *d = dev->data;

	d->fmt = (struct video_format){
		.pixelformat = VIDEO_PIX_FMT_GREY, .width = 320, .height = 240, .pitch = 320};
	return 0;
}

static struct dvp_data dvp_data_0;
DEVICE_DT_INST_DEFINE(0, dvp_init, NULL, &dvp_data_0, NULL, POST_KERNEL, 58, &dvp_api);
