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
    constexpr uint32_t audioFrameCount = 3;

    namespace SlotState {
        constexpr uint32_t Free = 0;
        constexpr uint32_t Writing = 1;
        constexpr uint32_t Ready = 2;
        constexpr uint32_t Reading = 3;
    }

    struct FrameSlot {
        Frame frame{};
        AnalyzedData analyzed{};
        AnalyzeDataDynamic dynamic{};
        std::atomic<uint32_t> state{SlotState::Free};
        std::atomic<uint32_t> sequence{0};
    };

    FrameSlot frames[audioFrameCount];
    uint32_t nextSequence = 0;

    float vReal[Consts::Samples];
    float vImag[Consts::Samples];
    auto FFT = ArduinoFFT<float>(vReal, vImag, Consts::Samples, Consts::SamplingFrequency, false);

    // Keep the preceding half-window so each FFT advances by SamplesHop.
    float previousSamples[Consts::SamplesHop]{};
    bool hasPreviousSamples = false;

    FrameSlot *acquireWritableFrame() {
        for (auto &slot : frames) {
            uint32_t expected = SlotState::Free;
            if (slot.state.compare_exchange_strong(
                    expected, SlotState::Writing, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return &slot;
            }
        }

        // If the display is behind, replace an unclaimed ready frame rather than
        // blocking microphone processing. A slot in Reading is never reclaimed.
        for (uint32_t attempt = 0; attempt < audioFrameCount; ++attempt) {
            int32_t oldestIndex = -1;
            uint32_t oldestSequence = 0;
            for (uint32_t i = 0; i < audioFrameCount; ++i) {
                if (frames[i].state.load(std::memory_order_acquire) != SlotState::Ready) {
                    continue;
                }
                const uint32_t sequence = frames[i].sequence.load(std::memory_order_relaxed);
                if (oldestIndex < 0 || static_cast<int32_t>(sequence - oldestSequence) < 0) {
                    oldestIndex = static_cast<int32_t>(i);
                    oldestSequence = sequence;
                }
            }
            if (oldestIndex < 0) {
                break;
            }

            uint32_t expected = SlotState::Ready;
            if (frames[oldestIndex].state.compare_exchange_strong(
                    expected, SlotState::Writing, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return &frames[oldestIndex];
            }
        }
        return nullptr;
    }

    FrameSlot *claimLatestReadyFrame() {
        FrameSlot *latest = nullptr;
        uint32_t latestSequence = 0;

        for (auto &slot : frames) {
            uint32_t expected = SlotState::Ready;
            if (!slot.state.compare_exchange_strong(
                    expected, SlotState::Reading, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                continue;
            }

            const uint32_t sequence = slot.sequence.load(std::memory_order_relaxed);
            if (latest == nullptr || static_cast<int32_t>(sequence - latestSequence) > 0) {
                if (latest != nullptr) {
                    latest->state.store(SlotState::Free, std::memory_order_release);
                }
                latest = &slot;
                latestSequence = sequence;
            } else {
                slot.state.store(SlotState::Free, std::memory_order_release);
            }
        }
        return latest;
    }

    void captureSamples(float *destination, const uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            float sample = 0.0f;
            if (!Mic::readSample(sample)) {
                sample = 0.0f;
            }
            destination[i] = sample;
        }
    }

    void captureWindow(Frame &frame) {
        if (!hasPreviousSamples) {
            // Prime a complete first FFT window; subsequent windows use 50% overlap.
            captureSamples(frame.samples, Consts::Samples);
            memcpy(previousSamples, frame.samples + Consts::SamplesHop, sizeof(previousSamples));
            hasPreviousSamples = true;
            return;
        }

        memcpy(frame.samples, previousSamples, sizeof(previousSamples));
        captureSamples(frame.samples + Consts::SamplesHop, Consts::SamplesHop);
        memcpy(previousSamples, frame.samples + Consts::SamplesHop, sizeof(previousSamples));
    }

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
        display.drawSettings();
    } else {
        display.drawMain(data, dynamic);
        display.drawRawAudio(frame, dynamic->loudnessDivider, dynamic->off);
        display.drawDebugBars(data, dynamic);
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
    // setup writes to sprite 0; make sure no boot-time DMA owns it before the
    // display loop begins using the two sprites as alternating render/DMA buffers.
    display.dmaWait();
    started.store(true, std::memory_order_release);
}


AnalyzeDataDynamic dynamic;

void loop() {
    audio::FrameSlot *slot = audio::acquireWritableFrame();
    if (slot == nullptr) {
        // This can only happen if all slots are concurrently owned; skip this
        // iteration rather than ever writing into a display-owned frame.
        delay(1);
        return;
    }
    Frame &frame = slot->frame;

    Timing::start(Timing::Id::MicStep);
    audio::captureWindow(frame);
    Timing::stop(Timing::Id::MicStep);
    counter::incMicDataCount();

    memcpy(audio::vReal, frame.samples, sizeof(audio::vReal));
    audio::fft();
    counter::incFFTCount();

    slot->analyzed = Analyze::calculate(&dynamic, audio::vReal);
    Analyze::checkChanges(&dynamic, slot->analyzed.peakPeakFrequencyValue);
    Analyze::analyzeFrequencies(&dynamic, &slot->analyzed);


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
        const auto level = static_cast<uint16_t>(slot->analyzed.peakPeakValue * UINT16_MAX / dynamic.floatingAverage);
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


    slot->dynamic = dynamic;
    slot->sequence.store(audio::nextSequence++, std::memory_order_relaxed);
    slot->state.store(audio::SlotState::Ready, std::memory_order_release);
}


void setup1() {
    while (!started.load(std::memory_order_acquire)) {
        delay(500);
    }
    Console::println("Starting loop1");
    Timing::setStart(1);
}


void loop1() {
    static bool renderedFramePending = false;
    static uint8_t latestLoudnessDivider = 40;
    bool processedFrame = false;

    // If the previous transfer has completed, submit the last fully rendered
    // back buffer before starting work on the other sprite.
    if (renderedFramePending && !display.dmaBusy()) {
        display.dmaWrite(true);
        renderedFramePending = false;
        counter::incDisplayRefreshCount();
    }

    if (audio::FrameSlot *slot = audio::claimLatestReadyFrame()) {
        processedFrame = true;
        latestLoudnessDivider = slot->dynamic.loudnessDivider;
        drawDisplay(&slot->analyzed, &slot->dynamic, slot->frame);
        // The frame is no longer referenced once the CPU has finished drawing;
        // the DMA reads the RGB565 sprite, not this audio slot.
        slot->state.store(audio::SlotState::Free, std::memory_order_release);
        renderedFramePending = true;

        // If the display was idle, start this frame immediately. Otherwise leave
        // it in the non-DMA sprite; newer frames can replace it while DMA runs.
        if (!display.dmaBusy()) {
            display.dmaWrite(true);
            renderedFramePending = false;
            counter::incDisplayRefreshCount();
        }
    }

    if (counter::check()) {
        display.dmaWait();
        const auto stats = counter::takeSnapshot();
        display.updateFPS(
            latestLoudnessDivider,
            static_cast<uint16_t>(stats.displayRefreshes),
            static_cast<uint16_t>(stats.ledUpdates),
            static_cast<uint16_t>(stats.fftCount),
            static_cast<uint16_t>(stats.micDataCount)
        );
        updateBrightness();
        // updateFPS writes directly to the TFT, so do it after waiting for the
        // old transfer and before launching the pending sprite DMA.
        if (renderedFramePending) {
            display.dmaWrite(true);
            renderedFramePending = false;
            counter::incDisplayRefreshCount();
        }
    }

    // Core 1 is now free to render during an in-flight DMA transfer. Yield when
    // there was no frame to process so this loop does not busy-spin.
    if (!processedFrame) {
        delay(1);
    }
}
