#include "pxt.h"

#include "kiddo_codal.h"

// MakeCode Arcade screen on the kidDo handheld (320x240 ST7789). The display driver is kidDo's own, from the
// codal-kiddo CODAL library (see its kiddo_codal.h); this file only turns MakeCode's 160x120 4-bit image into RGB565
// pixels, doubled in both directions.
//
// The display is updated column-first (its native order, so it doesn't tear): columns from the right edge to the
// left, each top to bottom. MakeCode stores its image the same way, column by column, 60 bytes per column, the lower
// nibble being the upper pixel. Every image column becomes two display columns of 240 pixels, rendered on the fly
// from the display's DMA interrupt into one of two column buffers.

namespace {

constexpr int WIDTH = 160;
constexpr int HEIGHT = 120;
constexpr int COLUMN_BYTES = HEIGHT / 2;

// the frame being sent: a copy of the image, so that the game can draw the next one meanwhile
uint8_t frame[WIDTH * COLUMN_BYTES];
// the palette as pairs of identical RGB565 pixels (vertical doubling), for the next frame and for the current one
uint32_t nextPalette[16];
uint32_t palette[16];
// two display columns (240 pixels each), sent alternately
uint32_t columns[2][kiddo_codal::display::HEIGHT / 2];
uint8_t const *source = nullptr;
volatile uint32_t nextColumn = 0;

bool initialized = false;

uint32_t rgb565x2(uint8_t r, uint8_t g, uint8_t b) {
    uint32_t c = ((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3);
    return c | (c << 16);
}

// Set only once the display is ready: the hardware's start-up lets other fibers run (its waits yield), and one that
// draws meanwhile comes here too (and waits in kiddo_codal::initialize()).
void initialize() {
    if (initialized)
        return;
    kiddo_codal::initialize();
    kiddo_codal::display::enable(0, 0, kiddo_codal::display::WIDTH, kiddo_codal::display::HEIGHT, true);
    initialized = true;
}

// Display update callback, called from update() and then from the display's DMA interrupt. Display column 2k and
// 2k + 1 are both image column WIDTH - 1 - k: the even call renders it, the odd one sends the same buffer again. By
// the time a buffer is rendered into, the display has finished sending it (it keeps one buffer in flight while it asks
// for the next).
void renderColumn(uint16_t *&buffer, uint32_t &bufferSize) {
    uint32_t i = nextColumn++;
    uint32_t *column = columns[(i / 2) & 1];
    if ((i & 1) == 0) {
        uint8_t const *src = source + (WIDTH - 1 - i / 2) * COLUMN_BYTES;
        for (int j = 0; j < COLUMN_BYTES; ++j) {
            uint8_t b = src[j];
            column[j * 2] = palette[b & 0x0f];
            column[j * 2 + 1] = palette[b >> 4];
        }
    }
    buffer = reinterpret_cast<uint16_t *>(column);
    bufferSize = kiddo_codal::display::HEIGHT;
}

void startFrame(uint8_t const *pixels) {
    memcpy(palette, nextPalette, sizeof(palette));
    source = pixels;
    nextColumn = 0;
}

} // namespace

namespace pxt {

//% expose
int setScreenBrightnessSupported() {
    return 1;
}

//% expose
void setScreenBrightness(int level) {
    initialize();
    if (level < 0)
        level = 0;
    if (level > 100)
        level = 100;
    kiddo_codal::display::setBrightness(level * 255 / 100);
}

//% expose
void setPalette(Buffer buf) {
    if (48 != buf->length)
        target_panic(PANIC_SCREEN_ERROR);
    for (int i = 0; i < 16; ++i)
        nextPalette[i] = rgb565x2(buf->data[i * 3], buf->data[i * 3 + 1], buf->data[i * 3 + 2]);
}

//% expose
void updateScreen(Image_ img) {
    if (!img)
        return;
    if (img->bpp() != 4 || img->width() != WIDTH || img->height() != HEIGHT)
        target_panic(PANIC_SCREEN_ERROR);
    initialize();
    // the previous frame is still being read from the copy
    while (kiddo_codal::display::updateActive())
        codal::schedule();
    memcpy(frame, img->pix(), sizeof(frame));
    startFrame(frame);
    kiddo_codal::display::update(renderColumn);
}

//% expose
void updateStats(String msg) {
    DMESG("stats: %s", msg->getUTF8Data());
}

void kiddoDrawPanicFrame(uint8_t const *pixels, uint8_t const *rgb888);

// For the flashing's screen (panic.cpp), from the USB interrupt, where the display's DMA interrupt can't come: lets the
// game's frame in progress finish (by polling), then draws the given frame the same way, into the display as the game
// left it. Does nothing if the screen was never used.
void kiddoDrawFlashModeFrame(uint8_t const *pixels, uint8_t const *rgb888) {
    if (!initialized)
        return;
    kiddo_codal::display::waitBlocking();
    for (int i = 0; i < 16; ++i)
        nextPalette[i] = rgb565x2(rgb888[i * 3], rgb888[i * 3 + 1], rgb888[i * 3 + 2]);
    startFrame(pixels);
    kiddo_codal::display::updateBlocking(renderColumn);
}

// For the panic screen (panic.cpp), after kiddo_codal::stopForPanic(): draws a frame in MakeCode's image format with
// the given RGB888 palette and waits until it is on the display, without interrupts or fibers. Does nothing if the
// screen was never used (the hardware is not initialized then).
void kiddoDrawPanicFrame(uint8_t const *pixels, uint8_t const *rgb888) {
    if (!initialized)
        return;
    // stopping the hardware reset the display
    kiddo_codal::display::enable(0, 0, kiddo_codal::display::WIDTH, kiddo_codal::display::HEIGHT, true);
    for (int i = 0; i < 16; ++i)
        nextPalette[i] = rgb565x2(rgb888[i * 3], rgb888[i * 3 + 1], rgb888[i * 3 + 2]);
    startFrame(pixels);
    kiddo_codal::display::updateBlocking(renderColumn);
}

} // namespace pxt
