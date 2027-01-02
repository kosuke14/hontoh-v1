#ifndef HONTOH_USB_H
#define HONTOH_USB_H

/*
 * Hontoh RTOS - native USB device (gadget) API for the X1600E DWC2 core.
 *
 * Implemented by rtos/src/platform/x1600/usb_dwc2.c (controller, PIO/"slave"
 * mode exactly like the stock Linux dwc2 gadget, which the stock dts runs
 * without "g-use-dma") and rtos/src/platform/x1600/usb_phy.c (Ingenic
 * "inno" UTMI PHY at 0x10078000 + CPM USBPCR/USBRDT/OPCR programming).
 * The controller interrupt is INTC flat IRQ 1 (stock dts otg_new@0x13500000,
 * interrupt-parent = INTC, interrupts = <1>).
 *
 * Scope of this milestone:
 *   - device mode only (USB gadget: mass storage in rtos/src/drivers/usb_msc.c)
 *   - high speed / full speed auto (DFG.DEVSPD_HS, speed reported at
 *     enumeration-done; low speed is not possible on the UTMI PHY)
 *   - control + bulk + interrupt endpoint types (isochronous is not wired)
 *   - PIO FIFO transfers with per-packet refill, no DMA, no malloc, no cache
 *     maintenance: everything moves through the core's internal SRAM FIFOs
 *
 * Host mode (USB DAC probing, usbhostprobe.c equivalents), USB Audio Class 2
 * and ADB are future work - see rtos/docs/USB.md.  There is no Linux
 * configfs/sysfs/udc abstraction here and none is planned.
 *
 * Threading model:
 *   - x1600 IRQ 1 handler runs from the INTC dispatch (EXL = 1).  It only
 *     moves FIFO data between the core and static request buffers, records
 *     completions in a static done-ring and signals a µITRON event flag.
 *     It never calls class callbacks, never allocates, never busy-waits
 *     longer than a register read.
 *   - hontoh_usb_poll() is the task-side event pump: it runs class
 *     completions, the EP0 control state machine (class setup handler) and
 *     bus-state callbacks.  Call it from a task of your own, or let
 *     hontoh_usb_init() create the built-in USB task (default), which does
 *     exactly that.  poll() is also safe (and useful) when the kernel is
 *     not running yet: everything then happens synchronously.
 *   - Class callbacks always run in task context.
 *
 * Return conventions: 0 on success, negative on error.  Error codes are
 * defined below (errno values; errno.h is deliberately not included so the
 * header stays usable from fully freestanding translation units).
 */

#include <stdint.h>
#include <stddef.h>

/* Error codes (errno values, like hontoh/nand.h). */
#define HUSB_EINVAL	(-22)
#define HUSB_ENODEV	(-19)
#define HUSB_ENOMEM	(-12)
#define HUSB_EIO	(-5)
#define HUSB_ETIME	(-62)
#define HUSB_ESHUTDOWN	(-108)	/* endpoint dead: reset / config change  */
#define HUSB_ECONNRESET	(-104)	/* request cancelled                     */
#define HUSB_EBUSY	(-16)
#define HUSB_ENOSYS	(-38)

/* ---- USB constants (only what this API needs; no Linux ch9.h) ---------- */

#define HUSB_DIR_IN		0x80u	/* device -> host (IN)               */
#define HUSB_DIR_OUT		0x00u
#define HUSB_EPADDR(ep, dir)	((uint8_t)((ep) | (dir)))

#define HUSB_XFER_CONTROL	0u
#define HUSB_XFER_ISO		1u
#define HUSB_XFER_BULK		2u
#define HUSB_XFER_INT		3u

/* USB 2.0 chapter 9 setup packet, little-endian fields as they arrive. */
struct husb_setup {
	uint8_t  bmRequestType;
	uint8_t  bRequest;
	uint16_t wValue;		/* LE on the wire, host order here    */
	uint16_t wIndex;
	uint16_t wLength;
};

#define HUSB_REQ_GET_STATUS	0x00u
#define HUSB_REQ_CLEAR_FEATURE	0x01u
#define HUSB_REQ_SET_FEATURE	0x03u
#define HUSB_REQ_SET_ADDRESS	0x05u
#define HUSB_REQ_GET_DESCRIPTOR	0x06u
#define HUSB_REQ_SET_DESCRIPTOR	0x07u
#define HUSB_REQ_GET_CONFIG	0x08u
#define HUSB_REQ_SET_CONFIG	0x09u
#define HUSB_REQ_GET_INTERFACE	0x0Au
#define HUSB_REQ_SET_INTERFACE	0x0Bu

#define HUSB_FEAT_ENDPOINT_HALT		0x00u
#define HUSB_FEAT_DEVICE_REMOTE_WAKEUP	0x01u
#define HUSB_FEAT_TEST_MODE		0x02u

#define HUSB_DESC_DEVICE	0x01u
#define HUSB_DESC_CONFIG	0x02u
#define HUSB_DESC_STRING	0x03u
#define HUSB_DESC_INTERFACE	0x04u
#define HUSB_DESC_ENDPOINT	0x05u
#define HUSB_DESC_QUALIFIER	0x06u

/* ---- Speed -------------------------------------------------------------- */

enum husb_speed {
	HUSB_SPEED_UNKNOWN = 0,
	HUSB_SPEED_LOW,			/* not produced by this core      */
	HUSB_SPEED_FULL,		/* 12 Mbit/s                      */
	HUSB_SPEED_HIGH,		/* 480 Mbit/s                     */
};

/* ---- Requests ----------------------------------------------------------- */

typedef void (*husb_req_done)(void *ctx, int status);

/*
 * One endpoint transfer.  The buffer must stay valid and untouched until the
 * completion runs.  Queue it with hontoh_usb_ep_queue(); on completion
 * status is 0 or a negative error.  Zero-length requests are allowed
 * (length 0 sends/receives one zero-length packet).  For IN requests,
 * req->zero forces a trailing zero-length packet when length is a multiple
 * of maxpacket (the EP0 reply path sets it automatically).
 */
struct husb_req {
	uint8_t  *buf;
	uint32_t  length;
	uint32_t  actual;		/* bytes moved when done             */
	uint8_t   zero;			/* IN: append ZLP                    */
	int       status;		/* 0 / negative after completion     */
	husb_req_done done;		/* runs in task context; may be NULL */
	void     *ctx;
};

/* ---- Endpoint handle ---------------------------------------------------- */

struct husb_ep;

/* ---- Class interface ----------------------------------------------------- */

/*
 * A class owns the descriptors and the protocol above EP0.  Exactly one
 * class may be registered at a time.  Every callback runs in task context
 * (either the built-in USB task or whoever calls hontoh_usb_poll()).
 */
struct hontoh_usb_class {
	const char *name;

	/*
	 * Standard requests the core does NOT handle itself come here, plus
	 * every class-specific request:
	 *   - GET_DESCRIPTOR (device/config/string/qualifier)
	 *   - GET/SET_CONFIGURATION, GET/SET_INTERFACE
	 *   - class requests (MSC BOT reset / Get Max LUN, ADB, ...)
	 * Reply with hontoh_usb_control_reply() / accept() / stall().  Return
	 * 0 when a reply is (or will be) queued, negative to STALL.  Note the
	 * core handles SET_ADDRESS, GET_STATUS and SET/CLEAR_FEATURE itself.
	 */
	int (*setup)(const struct husb_setup *setup);

	/* SET_CONFIGURATION(value): open/close the class endpoints. */
	int (*set_config)(uint8_t config_value);

	/* Bus events (all optional; pass NULL). */
	void (*reset)(void);		/* bus reset received                */
	void (*disconnect)(void);	/* VBUS/session dropped or soft disc */
	void (*suspend)(void);
	void (*resume)(void);
	void (*speed_changed)(enum husb_speed speed);

	/* Endpoint halt state changed (host SET/CLEAR FEATURE(ENDPOINT_HALT),
	 * or a class stall completed).  epaddr = 0x80|n for IN endpoints. */
	void (*halt_changed)(uint8_t epaddr, int stalled);

	/* Endpoint 0 OUT data stage payload (rare; MSC does not use it). */
	int (*control_out)(const struct husb_setup *setup,
			   const uint8_t *data, uint16_t len);
};

/* ---- Lifecycle ------------------------------------------------------------ */

/*
 * Bring up the controller + PHY, install the IRQ handler and (when the
 * µITRON kernel is running) start the built-in USB task.  The device stays
 * electrically disconnected (DCTL.SFTDISCON = 1) until
 * hontoh_usb_connect().  Idempotent; call before or after the class is
 * registered.  Returns 0, or a negative error when the controller is
 * missing (unexpected GSNPSID).
 */
int hontoh_usb_init(void);

/*
 * Soft connect (drop SFTDISCON; the DP pull-up makes the host see us) and
 * soft disconnect.  connect() also enables the event mask and arms EP0 for
 * the first setup packet.  Both require hontoh_usb_init() first.
 */
int hontoh_usb_connect(void);
int hontoh_usb_disconnect(void);

/* Register (or replace) the class.  Pass NULL to unregister.  A new class
 * while configured forces a disconnect first. */
int hontoh_usb_register_class(const struct hontoh_usb_class *cls);

/* Shut the controller down (masked IRQ, soft disconnect, PHY suspend). */
int hontoh_usb_shutdown(void);

/* ---- Endpoint API ---------------------------------------------------------- */

/*
 * Open (configure) a non-control endpoint.  type is HUSB_XFER_BULK or
 * HUSB_XFER_INT (isochronous is not supported yet).  maxpacket is 8..1024
 * (512 for bulk HS).  IN endpoints are assigned the smallest free
 * dedicated TX FIFO that holds two maxpackets, like the stock dwc2 gadget
 * FIFO allocator.  Returns NULL on error (bad number, no FIFO left, already
 * open).  epaddr 0 is EP0 (always open, never passed here).
 */
struct husb_ep *hontoh_usb_ep_open(uint8_t epaddr, uint8_t type,
				   uint16_t maxpacket);

/* Close: disable the endpoint, kill its pending requests, free the FIFO. */
int hontoh_usb_ep_close(struct husb_ep *ep);

/* Queue a transfer.  One request per endpoint is started immediately; the
 * driver keeps a small FIFO queue (depth 2) so streaming code can post the
 * next chunk before the previous completes.  Returns 0 queued, negative on
 * error.  Call from task context only. */
int hontoh_usb_ep_queue(struct husb_ep *ep, struct husb_req *req);

/* Force/clear STALL.  For EP0 use hontoh_usb_control_stall() instead. */
int hontoh_usb_ep_stall(struct husb_ep *ep, int stall);

/* 1 when the endpoint is currently halted. */
int hontoh_usb_ep_halted(struct husb_ep *ep);

/* Cancel a queued/active request (completion runs with -ECONNRESET). */
int hontoh_usb_ep_cancel(struct husb_ep *ep, struct husb_req *req);

/* ---- EP0 control transfer helpers (class setup handler) --------------------- */

/*
 * Queue the EP0 IN data stage (GET_DESCRIPTOR etc.).  len is clamped to the
 * setup wLength; a short packet ends the stage, a length that is an exact
 * multiple of 64 gets an automatic ZLP.  Returns 0 or negative.
 */
int hontoh_usb_control_reply(const void *data, uint16_t len);

/*
 * Accept the EP0 OUT data stage: arms EP0 OUT for wLength bytes; when the
 * data arrives the class control_out() callback runs with it.
 */
int hontoh_usb_control_accept(void);

/* STALL the current control transfer (ep0 stalls both directions). */
int hontoh_usb_control_stall(void);

/* Queue a zero-length status IN (SET_... style requests with wLength 0). */
int hontoh_usb_control_status_zlp(void);

/* ---- Event pump -------------------------------------------------------------- */

/*
 * Process everything the IRQ handler left behind: request completions
 * (class callbacks), pending EP0 setup packets (class setup handler), and
 * bus state events.  Call this from a task; it returns after the pending
 * work is done.  When the built-in USB task is running (default) you do
 * not need to call this, but it is harmless and lets you drive USB from
 * your own task instead.
 */
void hontoh_usb_poll(void);

/* ---- Introspection ------------------------------------------------------------ */

enum husb_state {
	HUSB_STATE_DOWN = 0,		/* not initialised / shut down      */
	HUSB_STATE_DISCONNECTED,	/* init, soft-disconnected          */
	HUSB_STATE_CONNECTED,		/* pull-up on, awaiting reset       */
	HUSB_STATE_DEFAULT,		/* addressed = 0, after reset       */
	HUSB_STATE_ADDRESSED,		/* SET_ADDRESS done                 */
	HUSB_STATE_CONFIGURED,		/* SET_CONFIGURATION(>0) accepted   */
	HUSB_STATE_SUSPENDED,
};

enum husb_state hontoh_usb_state(void);
enum husb_speed  hontoh_usb_speed(void);
uint8_t          hontoh_usb_address(void);
/* 1 when the PHY reports B-session valid (VBUS from a host).  Best effort:
 * reads GOTGCTL.BSESVLD, which depends on the PHY session comparators. */
int hontoh_usb_vbus_present(void);

/* Controller identity (GSNPSID) and hardware FIFO/EP inventory; returns 0
 * when the controller was probed, negative otherwise.  Any output pointer
 * may be NULL. */
int hontoh_usb_hw_info(uint32_t *snpsid, uint32_t *num_in_eps,
		       uint32_t *num_out_eps, uint32_t *dfifo_words,
		       int *dedicated_fifos);

#endif /* HONTOH_USB_H */
