/*
 STM32 USB DRM display driver

 Setup:
 - Match the STM32 USB vendor and product IDs.
 - Find its bulk OUT and IN endpoints.
 - Create one fixed 800x480 RGB565 DRM/KMS display.
 - Register it with Linux as /dev/dri/cardN.

 Each frame:
 - DRM selects a completed RGB565 framebuffer.
 - Copy its pixels into pending_frame.
 - A worker (work item frame_work) sends the frame to the STM32 over USB.
 - The STM32 page-flips at vblank and returns an acknowledgement.

 Disconnect:
 - Mark the display disconnected.
 - Stop pending USB work and shut down its DRM state.
 
 see docs/display-pipeline-diagrams for KMS obj specifics and how ours differs
 */

#include <linux/iosys-map.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

#include "display_protocol.h"

#define DRIVER_NAME "stm32_usb_drm"
#define DRIVER_DESC "STM32 USB RGB565 display"

#define USB_COMMAND_TIMEOUT_MS 2000
#define USB_FRAME_TIMEOUT_MS   5000
#define USB_FRAME_CHUNK_SIZE   16384U

struct stm32_usb_drm {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;

	struct usb_device *udev;
	struct device *dma_device;
	u8 bulk_out_endpoint;
	u8 bulk_in_endpoint;

	struct work_struct frame_work;
	struct mutex frame_lock;
	bool connected;
	bool pipe_enabled;
	bool frame_pending;
	u8 *pending_frame;
	u8 *tx_frame;
	u8 *usb_chunk;
	u8 command[DISPLAY_COMMAND_SIZE];
	u8 response[DISPLAY_RESPONSE_SIZE];
};

#define to_stm32_usb_drm(drm_dev) \
	container_of(drm_dev, struct stm32_usb_drm, drm)

static const struct drm_display_mode stm32_usb_mode = {
	.clock = 25000,
	.hdisplay = 800,
	.hsync_start = 808,
	.hsync_end = 812,
	.htotal = 820,
	.vdisplay = 480,
	.vsync_start = 488,
	.vsync_end = 492,
	.vtotal = 500,
	.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	.name = "800x480",
};

static void write_u16_le(u8 *bytes, u16 value)
{
	bytes[0] = value;
	bytes[1] = value >> 8;
}

static void write_u32_le(u8 *bytes, u32 value)
{
	bytes[0] = value;
	bytes[1] = value >> 8;
	bytes[2] = value >> 16;
	bytes[3] = value >> 24;
}

static u32 read_u32_le(const u8 *bytes)
{
	return (u32)bytes[0] |
	       ((u32)bytes[1] << 8) |
	       ((u32)bytes[2] << 16) |
	       ((u32)bytes[3] << 24);
}

static void stm32_usb_build_frame_command(struct stm32_usb_drm *display)
{
	memset(display->command, 0, sizeof(display->command));
	write_u32_le(&display->command[DISPLAY_COMMAND_MAGIC_OFFSET],
		     DISPLAY_COMMAND_MAGIC);
	display->command[DISPLAY_COMMAND_VERSION_OFFSET] =
		DISPLAY_COMMAND_VERSION;
	display->command[DISPLAY_COMMAND_CODE_OFFSET] =
		DISPLAY_COMMAND_FRAME_RGB565;
	write_u16_le(&display->command[DISPLAY_COMMAND_WIDTH_OFFSET],
		     DISPLAY_FRAME_WIDTH);
	write_u16_le(&display->command[DISPLAY_COMMAND_HEIGHT_OFFSET],
		     DISPLAY_FRAME_HEIGHT);
}

static int stm32_usb_bulk_out(struct stm32_usb_drm *display, void *data,
			      int length, int timeout)
{
	int actual_length = 0;
	int ret;

	ret = usb_bulk_msg(display->udev,
			   usb_sndbulkpipe(display->udev,
					       display->bulk_out_endpoint),
			   data, length, &actual_length, timeout);
	if (ret)
		return ret;
	if (actual_length != length)
		return -EIO;

	return 0;
}

static int stm32_usb_bulk_in(struct stm32_usb_drm *display, void *data,
			     int length, int timeout)
{
	int actual_length = 0;
	int ret;

	ret = usb_bulk_msg(display->udev,
			   usb_rcvbulkpipe(display->udev,
					       display->bulk_in_endpoint),
			   data, length, &actual_length, timeout);
	if (ret)
		return ret;
	if (actual_length != length)
		return -EIO;

	return 0;
}

static int stm32_usb_send_frame(struct stm32_usb_drm *display, const u8 *frame)
{
	size_t offset = 0;
	int ret;

	stm32_usb_build_frame_command(display);
	ret = stm32_usb_bulk_out(display, display->command,
				 DISPLAY_COMMAND_SIZE, USB_COMMAND_TIMEOUT_MS);
	if (ret)
		return ret;

	/* Keep each kernel USB buffer small and end every chunk on a USB packet. */
	while (offset < DISPLAY_FRAME_SIZE) {
		size_t length = min_t(size_t, USB_FRAME_CHUNK_SIZE,
				      DISPLAY_FRAME_SIZE - offset);

		memcpy(display->usb_chunk, frame + offset, length);
		ret = stm32_usb_bulk_out(display, display->usb_chunk, length,
					 USB_FRAME_TIMEOUT_MS);
		if (ret)
			return ret;

		offset += length;
	}

	ret = stm32_usb_bulk_in(display, display->response,
				DISPLAY_RESPONSE_SIZE, USB_COMMAND_TIMEOUT_MS);
	if (ret)
		return ret;

	if (read_u32_le(&display->response[DISPLAY_RESPONSE_MAGIC_OFFSET]) !=
		DISPLAY_RESPONSE_MAGIC ||
	    display->response[DISPLAY_RESPONSE_COMMAND_OFFSET] !=
		DISPLAY_COMMAND_FRAME_RGB565 ||
	    display->response[DISPLAY_RESPONSE_STATUS_OFFSET] !=
		DISPLAY_STATUS_OK)
		return -EPROTO;

	return 0;
}

static void stm32_usb_frame_work(struct work_struct *work)
{
	struct stm32_usb_drm *display =
		container_of(work, struct stm32_usb_drm, frame_work);
	int ret;

	for (;;) {
		u8 *old_tx_frame;

		mutex_lock(&display->frame_lock);
		if (!display->connected || !display->pipe_enabled ||
		    !display->frame_pending) {
			mutex_unlock(&display->frame_lock);
			return;
		}

		old_tx_frame = display->tx_frame;
		display->tx_frame = display->pending_frame;
		display->pending_frame = old_tx_frame;
		display->frame_pending = false;
		mutex_unlock(&display->frame_lock);

		ret = stm32_usb_send_frame(display, display->tx_frame);
		if (ret) {
			if (ret != -ENODEV && ret != -ECONNRESET &&
			    ret != -ESHUTDOWN)
				drm_err_ratelimited(&display->drm,
						    "frame transfer failed: %d\n",
						    ret);
			return;
		}
	}
}

static void stm32_usb_queue_frame(struct stm32_usb_drm *display,
				  struct drm_framebuffer *fb,
				  const struct iosys_map *source)
{
	const size_t row_bytes = DISPLAY_FRAME_WIDTH *
				 DISPLAY_FRAME_BYTES_PER_PIXEL;
	u32 row;

	if (!fb || fb->format->format != DRM_FORMAT_RGB565)
		return;

	mutex_lock(&display->frame_lock);
	if (!display->connected || !display->pipe_enabled) {
		mutex_unlock(&display->frame_lock);
		return;
	}

	for (row = 0; row < DISPLAY_FRAME_HEIGHT; ++row)
		iosys_map_memcpy_from(display->pending_frame + row * row_bytes,
				      source, row * fb->pitches[0], row_bytes);

	display->frame_pending = true;
	mutex_unlock(&display->frame_lock);

	schedule_work(&display->frame_work);
}

static int stm32_usb_connector_get_modes(struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &stm32_usb_mode);
	if (!mode)
		return 0;

	drm_mode_probed_add(connector, mode);
	return 1;
}

static enum drm_connector_status
stm32_usb_connector_detect(struct drm_connector *connector, bool force)
{
	(void)connector;
	(void)force;
	return connector_status_connected;
}

static const struct drm_connector_helper_funcs stm32_usb_connector_helpers = {
	.get_modes = stm32_usb_connector_get_modes,
};

// Callbgack table for core conenctor operations
static const struct drm_connector_funcs stm32_usb_connector_funcs = {
	.detect = stm32_usb_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static void stm32_usb_pipe_enable(struct drm_simple_display_pipe *pipe,
				  struct drm_crtc_state *crtc_state,
				  struct drm_plane_state *plane_state)
{
	struct stm32_usb_drm *display = to_stm32_usb_drm(pipe->crtc.dev);
	struct drm_shadow_plane_state *shadow =
		to_drm_shadow_plane_state(plane_state);

	(void)crtc_state;

	mutex_lock(&display->frame_lock);
	display->pipe_enabled = true;
	mutex_unlock(&display->frame_lock);

	stm32_usb_queue_frame(display, plane_state->fb, &shadow->data[0]);
}

static void stm32_usb_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct stm32_usb_drm *display = to_stm32_usb_drm(pipe->crtc.dev);

	mutex_lock(&display->frame_lock);
	display->pipe_enabled = false;
	display->frame_pending = false;
	mutex_unlock(&display->frame_lock);
	cancel_work_sync(&display->frame_work);
}

static void stm32_usb_pipe_update(struct drm_simple_display_pipe *pipe,
				  struct drm_plane_state *old_plane_state)
{
	struct stm32_usb_drm *display = to_stm32_usb_drm(pipe->crtc.dev);
	struct drm_plane_state *plane_state = pipe->plane.state;
	struct drm_shadow_plane_state *shadow =
		to_drm_shadow_plane_state(plane_state);

	(void)old_plane_state;

	stm32_usb_queue_frame(display, plane_state->fb, &shadow->data[0]);
}

static int stm32_usb_pipe_check(struct drm_simple_display_pipe *pipe,
				struct drm_plane_state *plane_state,
				struct drm_crtc_state *crtc_state)
{
	(void)pipe;

	/* Linux has no LTDC vblank interrupt, so DRM completes it in software. */
	crtc_state->no_vblank = true;

	if (plane_state->crtc_x != 0 || plane_state->crtc_y != 0 ||
	    plane_state->crtc_w != DISPLAY_FRAME_WIDTH ||
	    plane_state->crtc_h != DISPLAY_FRAME_HEIGHT ||
	    plane_state->src_x != 0 || plane_state->src_y != 0 ||
	    plane_state->src_w != (DISPLAY_FRAME_WIDTH << 16) ||
	    plane_state->src_h != (DISPLAY_FRAME_HEIGHT << 16))
		return -EINVAL;

	return 0;
}

static enum drm_mode_status
stm32_usb_mode_valid(struct drm_simple_display_pipe *pipe,
		     const struct drm_display_mode *mode)
{
	(void)pipe;
	return drm_mode_equal(mode, &stm32_usb_mode) ? MODE_OK : MODE_BAD;
}

static const struct drm_simple_display_pipe_funcs stm32_usb_pipe_funcs = {
	.check = stm32_usb_pipe_check,
	.mode_valid = stm32_usb_mode_valid,
	.enable = stm32_usb_pipe_enable,
	.disable = stm32_usb_pipe_disable,
	.update = stm32_usb_pipe_update,
	DRM_GEM_SIMPLE_DISPLAY_PIPE_SHADOW_PLANE_FUNCS,
};

static const u32 stm32_usb_formats[] = {
	DRM_FORMAT_RGB565,
};

static const u64 stm32_usb_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

DEFINE_DRM_GEM_FOPS(stm32_usb_drm_fops);

static struct drm_gem_object *
stm32_usb_gem_prime_import(struct drm_device *drm, struct dma_buf *dma_buf)
{
	struct stm32_usb_drm *display = to_stm32_usb_drm(drm);

	if (!display->dma_device)
		return ERR_PTR(-ENODEV);

	return drm_gem_prime_import_dev(drm, dma_buf, display->dma_device);
}

static const struct drm_driver stm32_usb_drm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.fops = &stm32_usb_drm_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
	.gem_prime_import = stm32_usb_gem_prime_import,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = 1,
	.minor = 0,
};

static const struct drm_mode_config_funcs stm32_usb_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static int stm32_usb_find_endpoints(struct usb_interface *interface,
				    struct stm32_usb_drm *display)
{
	struct usb_host_interface *alternate = interface->cur_altsetting;
	int index;

	for (index = 0; index < alternate->desc.bNumEndpoints; ++index) {
		struct usb_endpoint_descriptor *endpoint =
			&alternate->endpoint[index].desc;

		if (usb_endpoint_is_bulk_out(endpoint))
			display->bulk_out_endpoint = usb_endpoint_num(endpoint);
		else if (usb_endpoint_is_bulk_in(endpoint))
			display->bulk_in_endpoint = usb_endpoint_num(endpoint);
	}

	if (!display->bulk_out_endpoint || !display->bulk_in_endpoint)
		return -ENODEV;

	return 0;
}

static void stm32_usb_free_frames(struct drm_device *drm, void *data)
{
	struct stm32_usb_drm *display = data;

	(void)drm;
	vfree(display->pending_frame);
	vfree(display->tx_frame);
}

static void stm32_usb_put_dma_device(struct drm_device *drm, void *data)
{
	(void)drm;
	put_device(data);
}

/*
 * Set up one matched STM32 USB display.
 * - Allocate its driver state. Link work item func.
 * - Find its USB endpoints and allocate its frame buffers.
 * - Create its fixed 800x480 DRM (KMS) display pipeline. A bit different
 * 		from usual GPU + HDMI (see docs/display-pipeline-diagram.txt)
 * - Register the finished display with Linux.
 */
static int stm32_usb_probe(struct usb_interface *interface,
			   const struct usb_device_id *id)
{
	/* Declare ptrs to driver state, its DRM device, and the USB host's DMA device. */
	struct stm32_usb_drm *display;
	struct drm_device *drm;
	struct device *dma_device;
	int ret;

	(void)id;

	/* Ignore USB interfaces other than interface 0. */
	if (interface->cur_altsetting->desc.bInterfaceNumber !=
		DISPLAY_USB_INTERFACE)
		return -ENODEV;

	/* Allocate the display object and initialize its DRM member. */
	display = devm_drm_dev_alloc(&interface->dev, &stm32_usb_drm_driver,
				     struct stm32_usb_drm, drm);
	if (IS_ERR(display))
		return PTR_ERR(display);

	/* Save pointers to the DRM and USB devices. */
	drm = &display->drm;
	display->udev = interface_to_usbdev(interface);

	/* Initialize the unlocked mutex and the frame worker. */
	mutex_init(&display->frame_lock);

	// frame_work is a work item. It tells kernel "use this function later in a kernel worker thread"
	INIT_WORK(&display->frame_work, stm32_usb_frame_work);
	display->connected = true;

	/* Find the bulk OUT and IN endpoints. */
	ret = stm32_usb_find_endpoints(interface, display);
	if (ret)
		return ret;

	/* Allocate two zero-filled full frame buffers. */
	display->pending_frame = vzalloc(DISPLAY_FRAME_SIZE);
	display->tx_frame = vzalloc(DISPLAY_FRAME_SIZE);
	if (!display->pending_frame || !display->tx_frame) {
		vfree(display->pending_frame);
		vfree(display->tx_frame);
		return -ENOMEM;
	}

	/* Register automatic cleanup for both frame buffers. */
	ret = drmm_add_action_or_reset(drm, stm32_usb_free_frames, display);
	if (ret)
		return ret;

	/* Allocate the reusable buffer used for each USB chunk. */
	display->usb_chunk = drmm_kmalloc(drm, USB_FRAME_CHUNK_SIZE,
					   GFP_KERNEL);
	if (!display->usb_chunk)
		return -ENOMEM;

	/* Get the DMA device used for shared framebuffer imports. */
	dma_device = usb_intf_get_dma_device(interface);
	if (dma_device) {
		display->dma_device = dma_device;

		/* Register automatic cleanup for the DMA reference. */
		ret = drmm_add_action_or_reset(drm, stm32_usb_put_dma_device,
					       dma_device);
		if (ret)
			return ret;
	} else {
		drm_warn(drm, "buffer sharing is unavailable\n");
	}

	/* Initialize the DRM mode configuration. */
	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	/* Allow only 800x480 and prefer 16-bit shadow buffers. */
	drm->mode_config.min_width = DISPLAY_FRAME_WIDTH;
	drm->mode_config.max_width = DISPLAY_FRAME_WIDTH;
	drm->mode_config.min_height = DISPLAY_FRAME_HEIGHT;
	drm->mode_config.max_height = DISPLAY_FRAME_HEIGHT;
	drm->mode_config.preferred_depth = 16; //RGB565
	drm->mode_config.prefer_shadow = 1;
	drm->mode_config.funcs = &stm32_usb_mode_config_funcs;

	/* Create one drm connector for the USB display. Using connector helpers */
	drm_connector_helper_add(&display->connector,
				 &stm32_usb_connector_helpers);
	ret = drm_connector_init(drm, &display->connector,
				 &stm32_usb_connector_funcs,
				 DRM_MODE_CONNECTOR_USB);
	if (ret)
		return ret;

	/* Report the LCD size in millimetres. */
	display->connector.display_info.width_mm = 108;
	display->connector.display_info.height_mm = 65;

	/* Create one plane, CRTC, and encoder, then attach the connector. */
	ret = drm_simple_display_pipe_init(drm, &display->pipe,
					   &stm32_usb_pipe_funcs,
					   stm32_usb_formats,
					   ARRAY_SIZE(stm32_usb_formats),
					   stm32_usb_modifiers,
					   &display->connector);
	if (ret)
		return ret;

	/* Create the initial DRM state. */
	drm_mode_config_reset(drm);

	/* Save the DRM pointer so disconnect() can get it later. */
	usb_set_intfdata(interface, drm);

	/* Register the completed DRM device with Linux. This creates /dev/dri/cardN */
	ret = drm_dev_register(drm, 0);
	if (ret) {
		usb_set_intfdata(interface, NULL);
		return ret;
	}

	/* Add framebuffer-console support and report success. */
	drm_fbdev_shmem_setup(drm, 16);
	drm_info(drm, "registered 800x480 RGB565 USB display\n");
	return 0;
}

static void stm32_usb_disconnect(struct usb_interface *interface)
{
	struct drm_device *drm = usb_get_intfdata(interface);
	struct stm32_usb_drm *display;

	if (!drm)
		return;

	usb_set_intfdata(interface, NULL);
	display = to_stm32_usb_drm(drm);

	mutex_lock(&display->frame_lock);
	display->connected = false;
	display->frame_pending = false;
	mutex_unlock(&display->frame_lock);

	drm_dev_unplug(drm);
	cancel_work_sync(&display->frame_work);
	drm_atomic_helper_shutdown(drm);
}

static const struct usb_device_id stm32_usb_ids[] = {
	{ USB_DEVICE(DISPLAY_USB_VENDOR_ID, DISPLAY_USB_PRODUCT_ID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, stm32_usb_ids);

static struct usb_driver stm32_usb_driver = {
	.name = DRIVER_NAME,
	.probe = stm32_usb_probe,
	.disconnect = stm32_usb_disconnect,
	.id_table = stm32_usb_ids,
};

module_usb_driver(stm32_usb_driver);

MODULE_AUTHOR("Mukit");
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
