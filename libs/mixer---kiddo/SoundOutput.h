#pragma once

#include "pxt.h"

// Sound output for the kidDo handheld: the mixer streams to the NAU88C22 codec over I2S (headphones only on mk3),
// through kidDo's own audio driver from the codal-kiddo CODAL library (see its kiddo_codal.h).

class KiddoSound : public DataSink {
  public:
    static const int SAMPLE_RATE = 44100;

    KiddoSound(DataSource &source);

    int getSampleRate() { return SAMPLE_RATE; }

    // The mixer has data: starts the playback on the first call (the mixer is created before the game makes a sound,
    // so the codec is not set up from the constructor). Pulls at the codec's pace from then on.
    virtual int pullRequest();

    DataSource &source;

  private:
    bool started;
};

class SoundOutput {
  public:
    KiddoSound dac;

    SoundOutput(DataSource &data) : dac(data) {}

    // there is a single output (the headphones on kidDo mk3)
    void setOutput(int output) { (void)output; }
};
