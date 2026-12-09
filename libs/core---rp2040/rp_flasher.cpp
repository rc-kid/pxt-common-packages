#include "pxt.h"

#if CONFIG_ENABLED(DEVICE_USB)

#include "hf2.h"
#include "uf2hid.h"
#include "rp_flasher.h"

// ---------------------------------------------------------------------------------------------------------------------
// HF2 flashing for the RP2040/RP2350 (see rp_flasher.h), used by this package's hf2.cpp.
//
// The RP2040/RP2350 boot ROM speaks only USB mass storage and PICOBOOT, so the editor's HF2 flashing (pxtlib/hf2.ts)
// never finds a bootloader. The runtime acts as one instead, without a reboot:
// - START_FLASH (the editor's first step) switches to flash mode: BININFO answers as a bootloader from then on. The game
//   keeps running while the editor reads the flash (READ_WORDS) to find the blocks that changed;
// - the first WRITE_FLASH_PAGE stops the game for good: the board stops what must not go on and shows that the device
//   is being flashed (rp_flasher_board_enter()), then the RAM flasher below takes the USB connection over. With
//   interrupts off, it serves HF2 by polling the USB controller and writes every block, the runtime included (the code
//   it runs is in RAM). It writes a 4 KB sector at a time and skips sectors whose data is already there;
// - RESET_INTO_APP writes the last sector and reboots into the new firmware.
// A host that asks for RESET_INTO_BOOTLOADER instead (the editor does only if START_FLASH fails) gets the same after a
// reboot: the flash mode is marked in a watchdog scratch register (it survives the reset) and platform_init() calls
// rp_flash_mode_run(), which doesn't start the game. The board's hardware is not started then, so it shows nothing.
//
// The RAM flasher may not run any code from flash, nor read constants from there: the flash is erased under it. So
// everything it uses is marked __not_in_flash_func, and it copies data with its own loops (the C library's memcpy is
// in flash). Check every build: follow the calls from rp_flasher_run in the disassembly, none may lead into flash.
// Inside it the board can do what must go on meanwhile, e.g. talk to a power management MCU: rp_flasher_board_poll(),
// under the same rules.
// ---------------------------------------------------------------------------------------------------------------------

#include "pico.h"
#include "hardware/address_mapped.h"
#include "hardware/flash.h"
#include "hardware/regs/addressmap.h"
#include "hardware/structs/psm.h"
#include "hardware/structs/usb.h"
#include "hardware/structs/watchdog.h"
#include "hardware/timer.h"

// watchdog scratch registers 0..3 are free for applications (the boot ROM and pico-sdk use 4..7)
#define RP_FLASH_MODE_SCRATCH 0
#define RP_FLASH_MODE_MAGIC 0x46324648 // "HF2F"

// the RAM flasher reboots when the editor goes quiet for this long (e.g. it was closed during the flashing)
#define RP_FLASHER_IDLE_TIMEOUT_US (30 * 1000 * 1000)

static bool rpFlashMode = false;

// The board's part of the flashing (see rp_flasher.h): nothing by default.
extern "C" __attribute__((weak)) void rp_flasher_board_enter() {}
extern "C" __attribute__((weak)) void __not_in_flash_func(rp_flasher_board_poll)() {}

// Resets the whole chip, keeping the watchdog scratch registers. What pico-sdk's watchdog_reboot(0, 0, 0) does
// (this build doesn't link hardware_watchdog). In RAM, as the RAM flasher reboots with it.
static void __attribute__((noreturn)) __no_inline_not_in_flash_func(rp_reboot)() {
    hw_clear_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_ENABLE_BITS);
    watchdog_hw->scratch[4] = 0; // no reboot request for the boot ROM
    hw_set_bits(&psm_hw->wdsel, PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS));
    hw_set_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_TRIGGER_BITS);
    while (1) {
    }
}

namespace pxt {

bool rp_flash_mode() {
    return rpFlashMode;
}

void rp_flash_mode_start() {
    if (!rpFlashMode)
        DMESG("flash mode");
    rpFlashMode = true;
}

void rp_reboot_into_app() {
    watchdog_hw->scratch[RP_FLASH_MODE_SCRATCH] = 0;
    rp_reboot();
}

void rp_reboot_into_flash_mode() {
    watchdog_hw->scratch[RP_FLASH_MODE_SCRATCH] = RP_FLASH_MODE_MAGIC;
    rp_reboot();
}

// the HF2 interface does the rest, and the RAM flasher reboots at the end
void rp_flash_mode_run() {
    if (watchdog_hw->scratch[RP_FLASH_MODE_SCRATCH] != RP_FLASH_MODE_MAGIC)
        return;
    watchdog_hw->scratch[RP_FLASH_MODE_SCRATCH] = 0;
    rpFlashMode = true;
    DMESG("flash mode");
    // the host is reconnecting already (the editor gives up after a few attempts 500 ms apart): start USB now rather
    // than after usb_init()'s delay, which is for the game's own USB interfaces
    CodalUSB::usbInstance->start();
    while (true)
        fiber_sleep(1000);
}
} // namespace pxt

// ---------------------------------------------------------------------------------------------------------------------
// The RAM flasher. It takes over the USB connection as CODAL left it (address, configuration, endpoint buffers, data
// toggles) and polls the controller. It handles the HF2 commands of the editor's flashing (BININFO, START_FLASH,
// WRITE_FLASH_PAGE, RESET_INTO_APP) and, on endpoint 0, the few requests a host sends to a configured device
// (SET_CONFIGURATION and SET_INTERFACE, which reset the data toggles, CLEAR_FEATURE, GET_STATUS); anything else there
// is stalled. A bus reset (a new enumeration would need the descriptors) reboots.
// ---------------------------------------------------------------------------------------------------------------------

#define RP_FL_PACKET 64
#define RP_FL_MSG_SIZE (8 + 4 + RP_FLASH_PAGE_SIZE) // the biggest message we take: WRITE_FLASH_PAGE

static struct {
    uint8_t inEp, outEp;
    uint8_t inPid;  // PID of the next packet we send
    uint8_t outPid; // PID the OUT buffer is armed with
    uint32_t lastCommand;
    uint32_t sectorAddr; // the sector in `sector` (its XIP address), 0 if none
    bool sectorDirty;
    uint8_t sector[FLASH_SECTOR_SIZE];
    uint8_t msg[RP_FL_MSG_SIZE];
    uint32_t msgSize;
    uint8_t packet[RP_FL_PACKET];
} rpFl;

// the C library's copy and compare are in flash, and GCC turns plain loops into calls to them
#define RP_FL_FUNC(name) __attribute__((optimize("no-tree-loop-distribute-patterns"))) __no_inline_not_in_flash_func(name)

static void RP_FL_FUNC(rp_fl_copy)(volatile uint8_t *dst, const volatile uint8_t *src, uint32_t n) {
    while (n--)
        *dst++ = *src++;
}

static bool RP_FL_FUNC(rp_fl_equal)(const volatile uint8_t *a, const volatile uint8_t *b, uint32_t n) {
    while (n--)
        if (*a++ != *b++)
            return false;
    return true;
}

static volatile uint8_t *RP_FL_FUNC(rp_fl_in_buffer)(uint8_t ep) {
    return &usb_dpram->epx_data[(ep - 1) * 2 * 64]; // the layout of codal-rp2040's RP2040USB.cpp
}

static volatile uint8_t *RP_FL_FUNC(rp_fl_out_buffer)(uint8_t ep) {
    return &usb_dpram->epx_data[((ep - 1) * 2 + 1) * 64];
}

static void RP_FL_FUNC(rp_fl_arm_out)() {
    usb_dpram->ep_buf_ctrl[rpFl.outEp].out =
        RP_FL_PACKET | USB_BUF_CTRL_AVAIL | (rpFl.outPid ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID);
}

static void RP_FL_FUNC(rp_fl_ep0_send)(const uint8_t *data, uint32_t len) {
    rp_fl_copy(usb_dpram->ep0_buf_a, data, len);
    usb_dpram->ep_buf_ctrl[0].in = len | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL | USB_BUF_CTRL_DATA1_PID;
}

static void RP_FL_FUNC(rp_fl_reset_toggles)() {
    rpFl.inPid = 0;
    rpFl.outPid = 0;
    rp_fl_arm_out();
}

// a SETUP packet on endpoint 0
static void RP_FL_FUNC(rp_fl_setup)() {
    volatile uint8_t *s = usb_dpram->setup_packet;
    uint8_t requestType = s[0], request = s[1];
    uint16_t index = s[4] | (s[5] << 8);
    uint8_t status[2];
    status[0] = status[1] = 0;
    if (requestType == 0x00 && request == 9) { // SET_CONFIGURATION
        rp_fl_reset_toggles();
        rp_fl_ep0_send(status, 0);
    } else if (requestType == 0x01 && request == 11) { // SET_INTERFACE
        rp_fl_reset_toggles();
        rp_fl_ep0_send(status, 0);
    } else if (requestType == 0x02 && request == 1) { // CLEAR_FEATURE(ENDPOINT_HALT)
        if ((index & 0x7f) == rpFl.inEp && (index & 0x80))
            rpFl.inPid = 0;
        if ((index & 0x7f) == rpFl.outEp && !(index & 0x80)) {
            rpFl.outPid = 0;
            rp_fl_arm_out();
        }
        rp_fl_ep0_send(status, 0);
    } else if ((requestType & 0x80) && request == 0) { // GET_STATUS
        rp_fl_ep0_send(status, 2);
        // the status stage: a zero-length OUT packet
        usb_dpram->ep_buf_ctrl[0].out = RP_FL_PACKET | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_DATA1_PID;
    } else {
        hw_set_bits(&usb_hw->ep_stall_arm, USB_EP_STALL_ARM_EP0_IN_BITS | USB_EP_STALL_ARM_EP0_OUT_BITS);
        usb_dpram->ep_buf_ctrl[0].in = USB_BUF_CTRL_STALL;
        usb_dpram->ep_buf_ctrl[0].out = USB_BUF_CTRL_STALL;
    }
}

// Lets the board do its part and answers endpoint 0; reboots on a bus reset or when the editor has gone quiet.
static void RP_FL_FUNC(rp_fl_service)() {
    rp_flasher_board_poll();
    uint32_t ints = usb_hw->ints;
    if (ints & USB_INTS_BUS_RESET_BITS)
        rp_reboot();
    if (ints & USB_INTS_SETUP_REQ_BITS) {
        ((usb_hw_t *)hw_clear_alias_untyped(usb_hw))->sie_status = USB_SIE_STATUS_SETUP_REC_BITS;
        rp_fl_setup();
    }
    // completed buffers we don't wait for (endpoint 0, our IN packets): acknowledge them
    uint32_t done = usb_hw->buf_status & ~(1u << (rpFl.outEp * 2 + 1));
    if (done)
        usb_hw->buf_status = done;
    if (timer_hw->timerawl - rpFl.lastCommand > RP_FLASHER_IDLE_TIMEOUT_US)
        rp_reboot();
}

static void RP_FL_FUNC(rp_fl_send_packet)(const uint8_t *data, uint32_t len) {
    volatile uint32_t *ctrl = &usb_dpram->ep_buf_ctrl[rpFl.inEp].in;
    while (*ctrl & USB_BUF_CTRL_FULL)
        rp_fl_service();
    rp_fl_copy(rp_fl_in_buffer(rpFl.inEp), data, len);
    *ctrl = len | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL | (rpFl.inPid ? USB_BUF_CTRL_DATA1_PID : USB_BUF_CTRL_DATA0_PID);
    rpFl.inPid ^= 1;
    while (*ctrl & USB_BUF_CTRL_FULL)
        rp_fl_service();
}

// An HF2 response with up to 59 bytes of data, in one packet.
static void RP_FL_FUNC(rp_fl_respond)(uint16_t tag, uint8_t status, const uint8_t *data, uint32_t len) {
    rpFl.packet[0] = HF2_FLAG_CMDPKT_LAST | (4 + len);
    rpFl.packet[1] = tag & 0xff;
    rpFl.packet[2] = tag >> 8;
    rpFl.packet[3] = status;
    rpFl.packet[4] = 0;
    rp_fl_copy(rpFl.packet + 5, data, len);
    rp_fl_send_packet(rpFl.packet, 5 + len);
}

// Erases and programs one sector, from RAM (as the code that calls it).
static void __no_inline_not_in_flash_func(rp_program_sector)(uint32_t offset, const uint8_t *data) {
    flash_range_erase(offset, FLASH_SECTOR_SIZE);
    flash_range_program(offset, data, FLASH_SECTOR_SIZE);
}

static void RP_FL_FUNC(rp_fl_commit_sector)() {
    if (rpFl.sectorAddr && rpFl.sectorDirty) {
        rp_flasher_board_poll();
        rp_program_sector(rpFl.sectorAddr - XIP_BASE, rpFl.sector);
        rp_flasher_board_poll();
    }
    rpFl.sectorDirty = false;
}

static uint8_t RP_FL_FUNC(rp_fl_write_page)(uint32_t addr, const uint8_t *data) {
    if ((addr & (RP_FLASH_PAGE_SIZE - 1)) || addr < XIP_BASE || addr + RP_FLASH_PAGE_SIZE > XIP_BASE + RP_FLASH_SIZE)
        return HF2_STATUS_INVALID_STATE;
    uint32_t sector = addr & ~(uint32_t)(FLASH_SECTOR_SIZE - 1);
    if (sector != rpFl.sectorAddr) {
        rp_fl_commit_sector();
        rp_fl_copy(rpFl.sector, (const uint8_t *)sector, FLASH_SECTOR_SIZE);
        rpFl.sectorAddr = sector;
    }
    uint8_t *dst = rpFl.sector + (addr - sector);
    if (!rp_fl_equal(dst, data, RP_FLASH_PAGE_SIZE)) {
        rp_fl_copy(dst, data, RP_FLASH_PAGE_SIZE);
        rpFl.sectorDirty = true;
    }
    return HF2_STATUS_OK;
}

// One complete HF2 command in rpFl.msg.
static void RP_FL_FUNC(rp_fl_command)() {
    uint8_t *m = rpFl.msg;
    uint32_t cmd = m[0] | (m[1] << 8) | (m[2] << 16) | (m[3] << 24);
    uint16_t tag = m[4] | (m[5] << 8);
    rpFl.lastCommand = timer_hw->timerawl;
    switch (cmd) {
    case HF2_CMD_BININFO: {
        // mode, page size, number of pages, max message size, UF2 family (built here: no constants in flash)
        uint32_t info[5];
        info[0] = HF2_MODE_BOOTLOADER;
        info[1] = RP_FLASH_PAGE_SIZE;
        info[2] = RP_FLASH_SIZE / RP_FLASH_PAGE_SIZE;
        info[3] = HF2_BUF_SIZE;
        info[4] = PXT_UF2_FAMILY;
        rp_fl_respond(tag, HF2_STATUS_OK, (const uint8_t *)info, sizeof(info));
        break;
    }
    case HF2_CMD_START_FLASH:
        rp_fl_respond(tag, HF2_STATUS_OK, NULL, 0);
        break;
    case HF2_CMD_WRITE_FLASH_PAGE: {
        uint8_t status = HF2_STATUS_INVALID_STATE;
        if (rpFl.msgSize == RP_FL_MSG_SIZE) {
            uint32_t addr = m[8] | (m[9] << 8) | (m[10] << 16) | (m[11] << 24);
            status = rp_fl_write_page(addr, m + 12);
        }
        rp_fl_respond(tag, status, NULL, 0);
        break;
    }
    case HF2_CMD_RESET_INTO_APP:
        rp_fl_commit_sector();
        rp_fl_respond(tag, HF2_STATUS_OK, NULL, 0);
        rp_reboot();
        break;
    default:
        rp_fl_respond(tag, HF2_STATUS_INVALID_CMD, NULL, 0);
        break;
    }
}

// Takes over from CODAL inside the USB interrupt, with the first WRITE_FLASH_PAGE (msg, size) already received and not
// yet answered. inPid is the PID of the next IN packet, outPid the one the OUT buffer is armed with. Doesn't return.
static void __attribute__((noreturn)) RP_FL_FUNC(rp_flasher_run)(const uint8_t *msg, uint32_t size, uint8_t inEp,
                                                                  uint8_t outEp, uint8_t inPid, uint8_t outPid) {
    __asm volatile("cpsid i" ::: "memory");
    rpFl.inEp = inEp;
    rpFl.outEp = outEp;
    rpFl.inPid = inPid;
    rpFl.outPid = outPid;
    rpFl.sectorAddr = 0;
    rpFl.sectorDirty = false;
    rpFl.msgSize = size <= RP_FL_MSG_SIZE ? size : 0;
    rp_fl_copy(rpFl.msg, msg, rpFl.msgSize);
    rp_fl_command();
    rpFl.msgSize = 0;
    uint32_t outMask = 1u << (outEp * 2 + 1);
    while (true) {
        rp_fl_service();
        if (!(usb_hw->buf_status & outMask))
            continue;
        usb_hw->buf_status = outMask;
        volatile uint32_t *ctrl = &usb_dpram->ep_buf_ctrl[outEp].out;
        uint32_t len = *ctrl & USB_BUF_CTRL_LEN_MASK;
        rp_fl_copy(rpFl.packet, rp_fl_out_buffer(outEp), len > RP_FL_PACKET ? RP_FL_PACKET : len);
        rpFl.outPid ^= 1;
        rp_fl_arm_out();
        if (!len)
            continue;
        uint8_t flag = rpFl.packet[0] & HF2_FLAG_MASK, n = rpFl.packet[0] & HF2_SIZE_MASK;
        if (flag == HF2_FLAG_SERIAL_OUT || flag == HF2_FLAG_SERIAL_ERR || n > len - 1)
            continue;
        if (rpFl.msgSize + n > RP_FL_MSG_SIZE) {
            rpFl.msgSize = 0; // too big for us: drop it
            continue;
        }
        rp_fl_copy(rpFl.msg + rpFl.msgSize, rpFl.packet + 1, n);
        rpFl.msgSize += n;
        if (flag == HF2_FLAG_CMDPKT_LAST) {
            rp_fl_command();
            rpFl.msgSize = 0;
        }
    }
}

namespace pxt {
void rp_flasher_start(const uint8_t *msg, uint32_t size, uint8_t inEp, uint8_t outEp, uint8_t inPid, uint8_t outPid) {
    DMESG("flash mode: RAM flasher");
    rp_flasher_board_enter();
    rp_flasher_run(msg, size, inEp, outEp, inPid, outPid);
}
} // namespace pxt

#endif
