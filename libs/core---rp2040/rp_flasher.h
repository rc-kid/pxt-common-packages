#ifndef RP_FLASHER_H
#define RP_FLASHER_H

// HF2 flashing for the RP2040/RP2350 (rp_flasher.cpp): the runtime acts as the bootloader the editor looks for. Used by
// this package's hf2.cpp and platform.cpp.

#include <stdint.h>

#ifdef PICO_FLASH_SIZE_BYTES
#define RP_FLASH_SIZE PICO_FLASH_SIZE_BYTES
#else
#define RP_FLASH_SIZE (2 * 1024 * 1024)
#endif
#define RP_FLASH_PAGE_SIZE 256

namespace pxt {

// True in flash mode: BININFO then answers as a bootloader, with the flash geometry above.
bool rp_flash_mode();

// START_FLASH: flash mode without a reboot, the game runs on until the first block.
void rp_flash_mode_start();

// From platform_init(), before the game starts: after RESET_INTO_BOOTLOADER, serves the flashing instead (doesn't
// return then).
void rp_flash_mode_run();

// RESET_INTO_APP before any block came (after that, the RAM flasher answers it).
[[noreturn]] void rp_reboot_into_app();

// RESET_INTO_BOOTLOADER: reboots into flash mode.
[[noreturn]] void rp_reboot_into_flash_mode();

// The first WRITE_FLASH_PAGE, from the USB interrupt: the board stops and shows the flashing, then the RAM flasher
// takes the USB connection over and answers this command (msg, size: the whole HF2 message, not yet answered). inEp and
// outEp are the HF2 endpoints, inPid the PID of the next IN packet, outPid the PID the OUT buffer is armed with.
[[noreturn]] void rp_flasher_start(const uint8_t *msg, uint32_t size, uint8_t inEp, uint8_t outEp, uint8_t inPid,
                                   uint8_t outPid);

} // namespace pxt

// The board's part of the flashing, defined weak (doing nothing) in rp_flasher.cpp: a board package overrides them.
//
// rp_flasher_board_enter(): right before the RAM flasher takes over, from the USB interrupt. Stop what must not go on
// without the runtime (e.g. DMA that the runtime's interrupts feed) and show on the screen that the device is being
// flashed; the screen keeps the picture during the flashing. The game is stopped wherever it was and never runs again.
// This may still run from flash, but must not wait for interrupts (those of lower priority than USB can't come) or
// fibers: poll instead. The editor waits for the answer to the first block, so keep it well under a second.
//
// rp_flasher_board_poll(): called over and over from the RAM flasher, also while it waits for USB or for a sector to
// be written (so at least every ~50 ms): for what the board must keep doing during the flashing, e.g. answer a power
// management MCU. Interrupts are off and the flash may be erased at any moment, so the override must run from RAM
// only, like the flasher: mark it __not_in_flash_func, call nothing that is in flash (pico-sdk's functions mostly are,
// as are DMESG and memcpy), and keep its constants out of flash (no const tables or strings). Read the time from
// timer_hw->timerawl.
extern "C" void rp_flasher_board_enter();
extern "C" void rp_flasher_board_poll();

#endif
