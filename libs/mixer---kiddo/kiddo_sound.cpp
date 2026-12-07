#include "pxt.h"
#include "SoundOutput.h"

#include "kiddo_codal.h"

// The driver asks for the next block from its DMA interrupt (see kiddo_codal::audio::Callback). The mixer's blocks are
// 256 mono samples of OUTPUT_BITS (10) bits, offset to be positive. They become signed 16-bit stereo samples, and
// silence when the mixer has nothing to play: the stream keeps running once started.

namespace {

const uint32_t BLOCK_SAMPLES = 256;

int16_t buffers[2][BLOCK_SAMPLES * 2];
KiddoSound *instance = nullptr;

void render(int16_t *&buffer, uint32_t &stereoSamples) {
    static uint32_t next = 0;
    int16_t *out = buffers[next];
    next ^= 1;
    ManagedBuffer data = instance->source.pull();
    uint32_t n = data.length() / 2;
    if (n > BLOCK_SAMPLES)
        n = BLOCK_SAMPLES;
    int16_t const *samples = reinterpret_cast<int16_t const *>(data.getBytes());
    for (uint32_t i = 0; i < n; ++i) {
        int16_t s = static_cast<int16_t>((samples[i] - 512) * 64);
        out[i * 2] = s;
        out[i * 2 + 1] = s;
    }
    for (uint32_t i = n; i < BLOCK_SAMPLES; ++i) {
        out[i * 2] = 0;
        out[i * 2 + 1] = 0;
    }
    buffer = out;
    stereoSamples = BLOCK_SAMPLES;
}

} // namespace

KiddoSound::KiddoSound(DataSource &source) : source(source), started(false) {
    instance = this;
    source.connect(*this);
}

int KiddoSound::pullRequest() {
    if (!started) {
        started = true;
        kiddo_codal::initialize();
        kiddo_codal::audio::play(SAMPLE_RATE, render);
    }
    return DEVICE_OK;
}
