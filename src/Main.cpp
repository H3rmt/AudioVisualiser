#include <Analyze.hpp>
#include <Arduino.h>
#include <arduinoFFT.h>
#include <atomic>

#include <Core.hpp>
#include <Debug.hpp>
#include <Display.hpp>
#include <Mic.hpp>
#include <SettingsSync.hpp>
#include <Timing.hpp>

#include "Light.h"
#include "MultiplexedStrip.hpp"

Display::Display display;
Settings settings;

std::atomic<bool> started{false};

std::atomic<int32_t> readyFrameIndex{-1};

namespace counter {
    uint32_t updateBarInfoMillis = millis();

    /// Number of Display refreshes (reset every second)
    std::atomic<uint32_t> DisplayRefreshCount{0};

    /// Number of FFTs (reset every second)
    std::atomic<uint32_t> FFTCount{0};

    /// Number of MicDatas (reset every second)
    std::atomic<uint32_t> MicDataCount{0};

    // Number of LED updates per second
    std::atomic<uint32_t> LEDSUpdates{0};

    struct Snapshot {
        uint32_t displayRefreshes;
        uint32_t fftCount;
        uint32_t micDataCount;
        uint32_t ledUpdates;
    };

    void incDisplayRefreshCount() {
        DisplayRefreshCount.fetch_add(1, std::memory_order_relaxed);
    }

    void incFFTCount() {
        FFTCount.fetch_add(1, std::memory_order_relaxed);
    }

    void incMicDataCount() {
        MicDataCount.fetch_add(1, std::memory_order_relaxed);
    }

    void incLEDUpdates() {
        LEDSUpdates.fetch_add(1, std::memory_order_relaxed);
    }

    Snapshot takeSnapshot() {
        return {
            DisplayRefreshCount.exchange(0, std::memory_order_relaxed),
            FFTCount.exchange(0, std::memory_order_relaxed),
            MicDataCount.exchange(0, std::memory_order_relaxed),
            LEDSUpdates.exchange(0, std::memory_order_relaxed),
        };
    }

    bool check() {
        if (updateBarInfoMillis + 1000 < millis()) {
            updateBarInfoMillis = millis();
            return true;
        }
        return false;
    }
}


namespace audio {
    constexpr uint8_t audioFrameCount = 2;
    Frame audioFrames[audioFrameCount];
    AnalyzedData data[audioFrameCount];
    AnalyzeDataDynamic frameDynamic[audioFrameCount];

    float vReal[Consts::Samples];
    float vImag[Consts::Samples];
    auto FFT = ArduinoFFT<float>(vReal, vImag, Consts::Samples, Consts::SamplingFrequency, false);

    void fft() {
        memset(vImag, 0, sizeof(vImag));
        Timing::start(Timing::Id::FFT);
        FFT.windowing(FFTWindow::Hamming, FFTDirection::Forward);
        FFT.compute(FFTDirection::Forward);
        FFT.complexToMagnitude();
        Timing::stop(Timing::Id::FFT);
    }
}

void drawDisplay(const AnalyzedData *data, const AnalyzeDataDynamic *dynamic, const Frame &frame) {
    if (display.isSettingsMode()) {
        display.dmaWait();
        display.drawSettings();
        display.dmaWrite(true);
    } else {
        display.dmaWait();
        display.drawMain(data, dynamic);
        display.drawRawAudio(frame, dynamic->loudnessDivider, dynamic->off);
        display.drawDebugBars(data, dynamic);
        display.dmaWrite(true);
    }
}

void setup() {
    Debug::setupOnboardLeds();
    Debug::testOnboardLeds();
    Debug::progress(0);
    randomSeed(analogRead(26) * micros());

#ifdef CDEBUG
    Serial.begin(115200);
#ifdef WAIT_FOR_SERIAL
    while (!Serial.available()) {
        Debug::testOnboardLeds();
    }
    Serial.read();
#endif
#endif
    Console::println("\n\n");

#ifdef TEST_LEDS
    display.init(true, &settings);
#else
    display.init(false, &settings);
#endif

    Debug::progress(1);
    Console::println("Display setup complete");
    display.addInfoString("display setup finished", true);
    delay(500);

    display.drawBars();
    Debug::progress(2);
    Console::println("Display bars drawn");
    display.addInfoString("display bars drawn");
    delay(200);

    Debug::progress(3);
    Console::println("Analyze data initialized");
    delay(200);

    const uint32_t pio2MicReserve = Debug::reserveFreePioStateMachines(2);
    // const uint32_t pio1LedReserve = Debug::reserveFreePioStateMachines(1);
    Mic::setupMic();
    // Debug::releasePioStateMachines(1, pio1LedReserve);
    Debug::releasePioStateMachines(2, pio2MicReserve);
    Debug::printPioUsage("after mic init");
    Debug::progress(4);
    Console::println("Mic setup called");
    display.addInfoString("mic setup complete");
    delay(500);

    // const uint32_t pio2LedReserve = Debug::reserveFreePioStateMachines(2);
    setupLeds();
    // Debug::releasePioStateMachines(2, pio2LedReserve);
    Debug::progress(5);
    Console::println("LEDs setup complete");
    display.addInfoString("LED setup complete");
    delay(150);

#ifdef TEST_LEDS
    display.addInfoString("testing LED 1/4");
    selectOutput(0);
    one().testShow(0);
    two().testShow(0);
    Console::println("LEDs 1/4 tested");
    delay(150);
    display.addInfoString("testing LED 2/4", true);
    selectOutput(1);
    // leds::one.test(1);
    two().testShow(1);
    Console::println("LEDs 2/4 tested");
    delay(150);
    display.addInfoString("testing LED 3/4", true);
    selectOutput(2);
    one().testShow(2);
    two().testShow(2);
    Console::println("LEDs 3/4 tested");
    delay(150);
    display.addInfoString("testing LED 4/4", true);
    selectOutput(3);
    one().testShow(3);
    two().testShow(3);
    Console::println("LEDs 4/4 tested");
    delay(150);
#endif

    display.addInfoString("LED testing finished", true);
    Console::println("LEDs tested");
    Debug::progress(6);
    delay(150);

    // TODO load settings
    Debug::printPioUsage("after all init");
    Debug::progress(7);
    delay(50);

    Timing::setStart(0);
    started.store(true, std::memory_order_release);
}


uint8_t frameIndex = 0;
AnalyzeDataDynamic dynamic;

void loop() {
    Frame &frame = audio::audioFrames[frameIndex];

    Timing::start(Timing::Id::MicStep);
    for (uint16_t i = 0; i < Consts::SamplesCaptured;) {
        if (float sample = 0; Mic::readSample(sample)) {
            frame.samples[i++] = sample;
        } else {
            frame.samples[i++] = 0;
        }
    }
    Timing::stop(Timing::Id::MicStep);
    counter::incMicDataCount();

    const auto samples = &frame.samples[Consts::SamplesCapturedOffset];
    memcpy(audio::vReal, samples, sizeof(audio::vReal));
    audio::fft();
    counter::incFFTCount();

    audio::data[frameIndex] = Analyze::calculate(&dynamic, audio::vReal);
    Analyze::checkChanges(&dynamic, audio::data[frameIndex].peakPeakFrequencyValue);
    Analyze::analyzeFrequencies(&dynamic, &audio::data[frameIndex]);


    if (dynamic.off) {
        counter::incLEDUpdates();
        Timing::start(Timing::Id::DrawLedsOff);
        // one().offAnimation(0);
        two().offAnimation(0);
        selectOutput(0);
        // one().startShow();
        two().startShow();
        Timing::stop(Timing::Id::DrawLedsOff);
    } else {
        counter::incLEDUpdates();
        const auto level = static_cast<uint16_t>(audio::data[frameIndex].peakPeakValue * UINT16_MAX / dynamic.floatingAverage);
        const uint16_t offset = millis() * 12 % UINT16_MAX;
        Console::printf("leds: %f, %f\n\r", level, offset);

        Timing::start(Timing::Id::DrawLeds);
        // if (ledIndex == 0) {
        selectOutput(0);
        Settings ledSettings;
        SettingsSync::lock();
        ledSettings = settings;
        SettingsSync::unlock();
        renderStrip(one(), 0, ledSettings.frontCentre, level, offset, 20.0f, 15, 3, 1.3f, true);
        // renderStrip(one(), 0, settings.frontCentre, level, offset, 5.0f, 15, 3, 1.3f, true);
        renderStrip(two(), 0, ledSettings.leftFrontBack, level, offset, 2.0f, 15, 2, 1.0f, true);
        // one().startShow();
        two().startShow();
        sleep_us(100);
        // } else if (ledIndex == 1) {
        selectOutput(1);
        renderStrip(two(), 1, ledSettings.rightFrontBack, level, offset, 2.0f, 15, 2, 1.0f, true);
        two().startShow();
        sleep_us(100);

        // } else if (ledIndex == 2) {
        selectOutput(2);
        renderStrip(one(), 2, ledSettings.frontLeft, level, offset, 20.0f, 8, 3, 1.3f, true);
        // renderStrip(one(), 2, settings.frontLeft, level, offset, 5.0f, 8, 3, 1.3f, true);
        renderStrip(two(), 2, ledSettings.rightMiddle, level, offset, 1.0f, 15, 2, 1.0f, true);
        // one().startShow();
        two().startShow();
        sleep_us(100);
        // } else {
        selectOutput(3);
        renderStrip(one(), 3, ledSettings.frontRight, level, offset, 20.0f, 8, 3, 1.3f, true);
        // renderStrip(one(), 3, settings.frontRight, level, offset, 5.0f, 8, 3, 1.3f, true);
        renderStrip(two(), 3, ledSettings.leftMiddle, level, offset, 1.0f, 15, 2, 1.0f, true);
        // one().startShow();
        two().startShow();
        sleep_us(100);
        // }
        // one.testShow(ledIndex);
        Timing::stop(Timing::Id::DrawLeds);
    }


    int32_t expectedReadyFrame = -1;
    audio::frameDynamic[frameIndex] = dynamic;
    if (readyFrameIndex.compare_exchange_strong(
            expectedReadyFrame, frameIndex, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        frameIndex = frameIndex + 1;
        if (frameIndex >= audio::audioFrameCount) {
            frameIndex = 0;
        }
    }
}


void setup1() {
    while (!started.load(std::memory_order_acquire)) {
        delay(500);
    }
    Console::println("Starting loop1");
    Timing::setStart(1);
}


static Frame displayFrameSnapshot;
static AnalyzedData displayDataSnapshot;
static AnalyzeDataDynamic displayDynamicSnapshot;

void loop1() {
    int32_t readyIndex;
    while ((readyIndex = readyFrameIndex.load(std::memory_order_acquire)) == -1) {
        // The display has no work to do yet; yield core 1 instead of spinning.
        delay(1);
    }

    if (!display.dmaBusy()) {
        // Copy the complete published frame before releasing its slot. The producer
        // may reuse that slot as soon as readyFrameIndex is cleared.
        displayFrameSnapshot = audio::audioFrames[readyIndex];
        displayDataSnapshot = audio::data[readyIndex];
        displayDynamicSnapshot = audio::frameDynamic[readyIndex];
        readyFrameIndex.store(-1, std::memory_order_release);

        counter::incDisplayRefreshCount();
        drawDisplay(&displayDataSnapshot, &displayDynamicSnapshot, displayFrameSnapshot);
    } else {
        // Keep the UI's status value current even when this display frame is dropped.
        displayDynamicSnapshot = audio::frameDynamic[readyIndex];
        // Drop this display update when DMA is still busy; the producer can publish
        // a newer frame without waiting for a frame that cannot be displayed.
        readyFrameIndex.store(-1, std::memory_order_release);
    }

    if (counter::check()) {
        display.dmaWait();
        const auto stats = counter::takeSnapshot();
        display.updateFPS(
            displayDynamicSnapshot.loudnessDivider,
            static_cast<uint16_t>(stats.displayRefreshes),
            static_cast<uint16_t>(stats.ledUpdates),
            static_cast<uint16_t>(stats.fftCount),
            static_cast<uint16_t>(stats.micDataCount)
        );
        updateBrightness();
    }
}
