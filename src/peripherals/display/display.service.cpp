#include "./display.service.h"

#if defined(ENABLE_DISPLAY) && ENABLE_DISPLAY

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Arduino.h"
#include "LittleFS.h"
#include "SPI.h"
#include "SdFat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "./e32r28t_lgfx.h"

#ifndef DISPLAY_ROTATION
    #define DISPLAY_ROTATION 0
#endif

namespace
{
    portMUX_TYPE snapshotMux = portMUX_INITIALIZER_UNLOCKED;

    // Dark-mode palette (RGB565)
    constexpr std::uint16_t colBg = 0x0000;          // Pure black
    constexpr std::uint16_t colCard = 0x10A2;        // Deep charcoal
    constexpr std::uint16_t colBorder = 0x2965;      // Muted slate
    constexpr std::uint16_t colText = 0xFFFF;        // White
    constexpr std::uint16_t colMuted = 0x9CD3;       // Light gray
    constexpr std::uint16_t colAccent = 0x07FF;      // Cyan (primary split)
    constexpr std::uint16_t colForce = 0x07E0;       // Bright green (force curve)
    constexpr std::uint16_t colBleOn = 0x07E0;       // Green
    constexpr std::uint16_t colBleWait = 0xFD20;     // Amber
    constexpr std::uint16_t colBatLow = 0xF800;      // Red
    constexpr std::uint16_t colBatMid = 0xFD20;      // Amber
    constexpr std::uint16_t colBatHigh = 0x07E0;     // Green
    constexpr std::uint16_t colCharge = 0x07FF;      // Cyan (charging indicator)
    constexpr std::uint16_t colResetBtn = 0x2104;    // Dark button
    constexpr std::uint16_t colResetActive = 0xF800; // Red flash

    // Verified on hardware: IO34 is BAT_ADC behind a 2:1 divider (reads 2097 mV = 4.194 V on USB, no battery).
    constexpr int batteryAdcPin = 34;
    constexpr float batteryDividerRatio = 2.0F;
    constexpr float batteryMinV = 3.30F;
    constexpr float batteryMaxV = 4.15F;
    // TP4054 CHRG pin is not wired to an ESP32 GPIO; infer USB/float rail with hysteresis to avoid icon flicker.
    // (USB without battery measured ~4.19 V with brief dips under load.)
    constexpr float batteryPluggedOnV = 4.12F;
    constexpr float batteryPluggedOffV = 4.06F;

    // E32R28T onboard FM8002E speaker amplifier (no piezo buzzer; optional 2-pin speaker on SPK jack)
    constexpr int audioDacPin = 26;
    constexpr int audioEnablePin = 4; // Active-LOW enable

    // E32R28T microSD slot (VSPI, independent from HSPI TFT and soft-SPI touch)
    constexpr int sdSckPin = 18;
    constexpr int sdMisoPin = 19;
    constexpr int sdMosiPin = 23;
    constexpr int sdCsPin = 5;

    // Rolling session cap for internal LittleFS flash (SD card remains unlimited)
    constexpr std::size_t maxFlashSessions = 15;
    constexpr std::size_t statsPrevWindow = 10;

    // Session auto-pause detection: show summary popup after no strokes/impulses for this long.
    constexpr std::uint64_t idlePauseMs = 10'000ULL;

    // Colors for session summary popup
    constexpr std::uint16_t colPopupBg = 0x0841;    // Very dark slate
    constexpr std::uint16_t colResumeBtn = 0x0520;  // Deep green
    constexpr std::uint16_t colSaveBtn = 0x03EF;    // Teal/cyan

    // Portrait popup geometry (212 x 248 centered on 240 x 320)
    constexpr int popX = 14;
    constexpr int popY = 38;
    constexpr int popW = 212;
    constexpr int popH = 248;
    constexpr int popBtnY = popY + popH - 44;
    constexpr int popBtnH = 34;
    constexpr int resumeBtnX = popX + 8;
    constexpr int resumeBtnW = 92;
    constexpr int saveBtnX = popX + popW - 8 - 94;
    constexpr int saveBtnW = 94;

    // Portrait layout geometry (240 x 320)
    constexpr int screenW = 240;
    constexpr int screenH = 320;
    constexpr int pad = 6;
    constexpr int cardW = screenW - 2 * pad;            // 228
    constexpr int halfW = (cardW - pad) / 2;            // 111
    constexpr int rightX = pad + halfW + pad;           // 123

    constexpr int headerY = 0;
    constexpr int headerH = 22;

    constexpr int splitY = 26;
    constexpr int splitH = 74;

    constexpr int row2Y = 106;
    constexpr int row2H = 54;

    constexpr int row3Y = 166;
    constexpr int row3H = 54;

    constexpr int curveY = 226;
    constexpr int curveH = 56;

    constexpr int btnY = 288;
    constexpr int btnH = 26;
    constexpr int resetBtnX = pad;
    constexpr int resetBtnW = 136;
    constexpr int statsBtnX = resetBtnX + resetBtnW + pad;
    constexpr int statsBtnW = cardW - resetBtnW - pad; // 86

    struct DisplayState
    {
        // Baselines used by the on-screen RESET/SAVE buttons (display-only, does not alter BLE/physics)
        float baseDistanceMeters = 0.0F;
        unsigned short baseStrokeCount = 0U;
        unsigned long long workoutStartMs = 0ULL;
        unsigned long long lastActivityMs = 0ULL;
        bool workoutActive = false;

        // Running session averages for summary popup
        unsigned short lastPowerStrokeCount = 0U;
        float powerSumWatts = 0.0F;
        unsigned int powerSampleCount = 0U;
        unsigned int lastActivityImpulseUs = 0U;
        unsigned short lastActivityStrokeCount = 0U;
        int lastActivityDistM = 0;

        // Summary popup & stats page state
        bool summaryOpen = false;
        bool statsOpen = false;
        unsigned int statsOpenImpulseUs = 0U;
        unsigned short statsOpenStrokeCount = 0U;
        unsigned long long pauseOpenedAtMs = 0ULL;
        unsigned int pauseImpulseUs = 0U;
        unsigned short pauseStrokeCount = 0U;
        int summaryElapsedSec = 0;
        int summaryDistM = 0;
        unsigned short summaryStrokes = 0U;
        float summaryAvgSplitSec = 0.0F;
        int summaryAvgWatts = 0;
        int summaryAvgSpm = 0;

        // Previous values for incremental pace/SPM computation
        float prevDistanceMeters = 0.0F;
        unsigned long long prevRevTimeUs = 0ULL;
        unsigned short prevStrokeCount = 0U;
        unsigned long long prevStrokeTimeUs = 0ULL;

        // Rendered values for flicker-free partial updates
        float shownSplitSec = -1.0F;
        int shownWatts = -1;
        int shownSpm = -1;
        int shownDistanceM = -1;
        int shownElapsedSec = -1;
        int shownStrokeCount = -1;
        int shownDrag = -1;
        bool shownBle = false;
        bool bleInit = false;
        int shownBatPct = -1;
        bool shownPlugged = false;
        bool batInit = false;
        std::uint32_t lastBatReadMs = 0;
        std::uint32_t lastTouchMs = 0;
        bool resetFlash = false;
    };

    LGFX_E32R28T tft;
    SPIClass sdSpi(VSPI);
    bool backlightEnabled = true;

    void playEndBeep()
    {
        digitalWrite(audioEnablePin, LOW); // Enable FM8002E amp
        vTaskDelay(pdMS_TO_TICKS(10));
        tone(audioDacPin, 880, 90);
        vTaskDelay(pdMS_TO_TICKS(140));
        tone(audioDacPin, 1175, 130);
        vTaskDelay(pdMS_TO_TICKS(140));
        noTone(audioDacPin);
        digitalWrite(audioEnablePin, HIGH); // Mute amp when idle
    }

    void formatSplit(const float splitSec, char *out, const std::size_t outSize)
    {
        if (splitSec <= 0.0F || splitSec > 999.0F)
        {
            std::snprintf(out, outSize, "--:--.-");
            return;
        }
        const int tenthsTotal = static_cast<int>(std::lround(splitSec * 10.0F));
        const int mins = tenthsTotal / 600;
        const int secs = (tenthsTotal / 10) % 60;
        const int tenths = tenthsTotal % 10;
        std::snprintf(out, outSize, "%d:%02d.%d", mins, secs, tenths);
    }

    void formatElapsed(const int elapsedSec, char *out, const std::size_t outSize)
    {
        const int clamped = elapsedSec < 0 ? 0 : elapsedSec;
        const int mins = clamped / 60;
        const int secs = clamped % 60;
        std::snprintf(out, outSize, "%02d:%02d", mins, secs);
    }

    void drawSplash()
    {
        tft.fillScreen(colBg);

        // Centered vector emblem (y center ~116): flywheel ring + oar + rower + water waves
        constexpr int cx = screenW / 2;
        constexpr int cy = 112;

        // Subtle outer flywheel ring & inner tick accents
        tft.drawCircle(cx, cy, 56, colBorder);
        tft.drawCircle(cx, cy, 55, colBorder);
        tft.fillCircle(cx, cy, 50, colCard);
        for (int a = 0; a < 360; a += 60)
        {
            const float rad = static_cast<float>(a) * 0.01745329F;
            const int x1 = cx + static_cast<int>(std::cos(rad) * 44.0F);
            const int y1 = cy + static_cast<int>(std::sin(rad) * 44.0F);
            const int x2 = cx + static_cast<int>(std::cos(rad) * 49.0F);
            const int y2 = cy + static_cast<int>(std::sin(rad) * 49.0F);
            tft.drawLine(x1, y1, x2, y2, colMuted);
        }

        // Stylized rowing shell (hull)
        tft.fillRoundRect(cx - 38, cy + 8, 76, 7, 3, colText);
        tft.fillTriangle(cx - 46, cy + 10, cx - 36, cy + 8, cx - 36, cy + 14, colText);
        tft.fillTriangle(cx + 46, cy + 10, cx + 36, cy + 8, cx + 36, cy + 14, colText);

        // Minimalist rower silhouette (leaning into the drive)
        tft.fillCircle(cx + 6, cy - 18, 7, colAccent);                         // Head
        tft.fillTriangle(cx - 6, cy + 7, cx + 4, cy - 10, cx + 10, cy + 7, colAccent); // Torso
        tft.drawWideLine(cx + 2, cy - 6, cx - 14, cy - 2, 3.0F, colAccent);    // Arms to handle

        // Oar shaft + blade sweeping into the water
        tft.drawWideLine(cx - 16, cy - 2, cx + 22, cy + 20, 2.5F, colText);
        tft.fillTriangle(cx + 18, cy + 18, cx + 32, cy + 22, cx + 28, cy + 28, colForce);

        // Layered water ripples beneath shell
        tft.drawArc(cx - 20, cy + 31, 14, 12, 210, 330, colAccent);
        tft.drawArc(cx, cy + 31, 14, 12, 210, 330, colAccent);
        tft.drawArc(cx + 20, cy + 31, 14, 12, 210, 330, colAccent);
        tft.drawFastHLine(cx - 32, cy + 28, 64, colForce);

    // Bold "ESP ROWER" wordmark (FreeSansBold18pt7b, mathematically centered)
        tft.setFont(&fonts::FreeSansBold18pt7b);
        tft.setTextSize(1);
        tft.setTextDatum(textdatum_t::top_left);
        const int wEsp = tft.textWidth("ESP ");
        const int wRower = tft.textWidth("ROWER");
        const int wordX = (screenW - (wEsp + wRower)) / 2;
        constexpr int wordY = 186;
        tft.setTextColor(colAccent, colBg);
        tft.drawString("ESP ", wordX, wordY);
        tft.setTextColor(colText, colBg);
        tft.drawString("ROWER", wordX + wEsp, wordY);

        // Thin divider accent line
        tft.fillRect(cx - 54, wordY + 34, 108, 2, colAccent);

        // Minimal subtitle
        tft.setFont(&fonts::Font0);
        tft.setTextDatum(textdatum_t::top_center);
        tft.setTextSize(1);
        tft.setTextColor(colMuted, colBg);
        tft.drawString("WATERROWER A1  |  E32R28T", cx, wordY + 44);

        // Bottom boot progress bar animation (~1.6 s total)
        constexpr int barW = 140;
        constexpr int barH = 5;
        constexpr int barX = (screenW - barW) / 2;
        constexpr int barY = 278;
        tft.drawRoundRect(barX, barY, barW, barH, 2, colBorder);
        for (int step = 1; step <= 16; ++step)
        {
            const int fillW = ((barW - 2) * step) / 16;
            tft.fillRect(barX + 1, barY + 1, fillW, barH - 2, colAccent);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    void drawCardFrame(const int x, const int y, const int w, const int h, const char *label)
    {
        tft.fillRoundRect(x, y, w, h, 6, colCard);
        tft.drawRoundRect(x, y, w, h, 6, colBorder);
        tft.setFont(&fonts::Font0);
        tft.setTextDatum(textdatum_t::top_left);
        tft.setTextColor(colMuted, colCard);
        tft.setTextSize(1);
        tft.drawString(label, x + 7, y + 5);
    }

    void drawStaticDashboard()
    {
        tft.fillScreen(colBg);

        // Header ("ESP ROWER" matches boot logo and leaves clean space for battery + BT icons)
        tft.setFont(&fonts::FreeSansBold9pt7b);
        tft.setTextDatum(textdatum_t::middle_left);
        tft.setTextSize(1);
        tft.setTextColor(colAccent, colBg);
        tft.drawString("ESP", pad + 2, headerY + headerH / 2);
        const int espW = tft.textWidth("ESP ");
        tft.setTextColor(colText, colBg);
        tft.drawString("ROWER", pad + 2 + espW, headerY + headerH / 2);

        // Metric card frames
        drawCardFrame(pad, splitY, cardW, splitH, "SPLIT /500m");
        drawCardFrame(pad, row2Y, halfW, row2H, "WATTS");
        drawCardFrame(rightX, row2Y, halfW, row2H, "SPM");
        drawCardFrame(pad, row3Y, halfW, row3H, "DISTANCE (m)");
        drawCardFrame(rightX, row3Y, halfW, row3H, "TIME");
        drawCardFrame(pad, curveY, cardW, curveH, "FORCE CURVE");

        // Bottom action bar: RESET (left) + STATS (right)
        tft.fillRoundRect(resetBtnX, btnY, resetBtnW, btnH, 5, colResetBtn);
        tft.drawRoundRect(resetBtnX, btnY, resetBtnW, btnH, 5, colBorder);
        tft.setFont(&fonts::FreeSansBold9pt7b);
        tft.setTextDatum(textdatum_t::middle_center);
        tft.setTextColor(colText, colResetBtn);
        tft.setTextSize(1);
        tft.drawString("RESET", resetBtnX + resetBtnW / 2, btnY + btnH / 2);

        tft.fillRoundRect(statsBtnX, btnY, statsBtnW, btnH, 5, colSaveBtn);
        tft.drawRoundRect(statsBtnX, btnY, statsBtnW, btnH, 5, colAccent);
        tft.setTextColor(colText, colSaveBtn);
        tft.drawString("STATS", statsBtnX + statsBtnW / 2, btnY + btnH / 2);
    }

    int readBatteryPinMv()
    {
        std::array<int, 5> samples{};
        for (auto &s : samples)
        {
            s = static_cast<int>(analogReadMilliVolts(batteryAdcPin));
        }
        std::sort(samples.begin(), samples.end());
        return samples[samples.size() / 2];
    }

    void drawBatteryIcon(const int percent, const bool plugged)
    {
        // Compact icon left of the Bluetooth rune (no % text)
        constexpr int iconX = 178;
        constexpr int iconY = 4;
        constexpr int iconW = 28;
        constexpr int iconH = 14;

        tft.fillRect(iconX - 2, 2, iconW + 6, 18, colBg);

        if (plugged)
        {
            // Cyan battery outline with crisp horizontal 2-prong plug symbol inside
            tft.drawRoundRect(iconX, iconY, iconW, iconH, 2, colCharge);
            tft.fillRect(iconX + iconW, iconY + 4, 2, 6, colCharge);

            // Plug cord (left) + body (center) + two prongs (right)
            tft.fillRect(iconX + 3, iconY + 6, 5, 2, colCharge);
            tft.fillRect(iconX + 8, iconY + 3, 7, 8, colCharge);
            tft.fillRect(iconX + 15, iconY + 4, 6, 2, colCharge);
            tft.fillRect(iconX + 15, iconY + 8, 6, 2, colCharge);
            return;
        }

        const std::uint16_t fillCol = percent < 20 ? colBatLow : (percent < 50 ? colBatMid : colBatHigh);

        // White battery outline + positive terminal nub
        tft.drawRoundRect(iconX, iconY, iconW, iconH, 2, colText);
        tft.fillRect(iconX + iconW, iconY + 4, 2, 6, colText);

        // Charge fill bar
        const int maxFillW = iconW - 4;
        const int fillW = std::clamp((percent * maxFillW + 50) / 100, 0, maxFillW);
        if (fillW > 0)
        {
            tft.fillRect(iconX + 2, iconY + 2, fillW, iconH - 4, fillCol);
        }
    }

    void drawSummaryPopup(const DisplayState &state)
    {
        tft.fillRoundRect(popX, popY, popW, popH, 8, colPopupBg);
        tft.drawRoundRect(popX, popY, popW, popH, 8, colAccent);
        tft.drawRoundRect(popX + 1, popY + 1, popW - 2, popH - 2, 7, colBorder);

        tft.setFont(&fonts::FreeSansBold12pt7b);
        tft.setTextDatum(textdatum_t::top_center);
        tft.setTextColor(colAccent, colPopupBg);
        tft.setTextSize(1);
        tft.drawString("SESSION END?", popX + popW / 2, popY + 10);

        tft.drawFastHLine(popX + 10, popY + 34, popW - 20, colBorder);

        char val[24];
        auto drawRow = [](const int rowIndex, const char *label, const char *value, const std::uint16_t valColor)
        {
            const int y = popY + 46 + rowIndex * 24;
            tft.setFont(&fonts::Font0);
            tft.setTextDatum(textdatum_t::middle_left);
            tft.setTextColor(colMuted, colPopupBg);
            tft.setTextSize(1);
            tft.drawString(label, popX + 14, y);
            tft.setFont(&fonts::FreeSansBold9pt7b);
            tft.setTextDatum(textdatum_t::middle_right);
            tft.setTextColor(valColor, colPopupBg);
            tft.setTextSize(1);
            tft.drawString(value, popX + popW - 14, y);
        };

        formatElapsed(state.summaryElapsedSec, val, sizeof(val));
        drawRow(0, "TIME", val, colText);

        std::snprintf(val, sizeof(val), "%d m", state.summaryDistM);
        drawRow(1, "DISTANCE", val, colText);

        std::snprintf(val, sizeof(val), "%u", state.summaryStrokes);
        drawRow(2, "STROKES", val, colText);

        formatSplit(state.summaryAvgSplitSec, val, sizeof(val));
        drawRow(3, "AVG SPLIT", val, colAccent);

        std::snprintf(val, sizeof(val), "%d W", state.summaryAvgWatts);
        drawRow(4, "AVG WATTS", val, colText);

        std::snprintf(val, sizeof(val), "%d", state.summaryAvgSpm);
        drawRow(5, "AVG SPM", val, colText);

        // RESUME button (green, left)
        tft.fillRoundRect(resumeBtnX, popBtnY, resumeBtnW, popBtnH, 6, colResumeBtn);
        tft.drawRoundRect(resumeBtnX, popBtnY, resumeBtnW, popBtnH, 6, colForce);
        tft.setFont(&fonts::FreeSansBold9pt7b);
        tft.setTextDatum(textdatum_t::middle_center);
        tft.setTextColor(colText, colResumeBtn);
        tft.setTextSize(1);
        tft.drawString("RESUME", resumeBtnX + resumeBtnW / 2, popBtnY + popBtnH / 2);

        // SAVE button (cyan/teal, right)
        tft.fillRoundRect(saveBtnX, popBtnY, saveBtnW, popBtnH, 6, colSaveBtn);
        tft.drawRoundRect(saveBtnX, popBtnY, saveBtnW, popBtnH, 6, colAccent);
        tft.setTextColor(colText, colSaveBtn);
        tft.drawString("SAVE", saveBtnX + saveBtnW / 2, popBtnY + popBtnH / 2);
    }

    struct SessionRecord
    {
        int id = 0;
        int elapsedSec = 0;
        int distanceM = 0;
        unsigned short strokes = 0U;
        float avgSplitSec = 0.0F;
        int avgWatts = 0;
        int avgSpm = 0;
    };

    bool parseSessionLine(const char *line, SessionRecord &out)
    {
        unsigned int strokesTmp = 0U;
        const int parsed = std::sscanf(line, "%d,%d,%d,%u,%f,%d,%d",
                                       &out.id, &out.elapsedSec, &out.distanceM,
                                       &strokesTmp, &out.avgSplitSec, &out.avgWatts, &out.avgSpm);
        if (parsed != 7 || out.id <= 0)
        {
            return false;
        }
        out.strokes = static_cast<unsigned short>(strokesTmp);
        return true;
    }

    struct SaveResult
    {
        int sessionId = -1;
        bool onSd = false;
    };

    template <typename FileT>
    std::vector<SessionRecord> readSessionsFromFile(FileT &file)
    {
        std::vector<SessionRecord> records;
        char line[96];
        std::size_t pos = 0;
        while (file && file.available())
        {
            const int ch = file.read();
            if (ch < 0)
            {
                break;
            }
            if (ch == '\r')
            {
                continue;
            }
            if (ch == '\n')
            {
                line[pos] = '\0';
                SessionRecord rec{};
                if (parseSessionLine(line, rec))
                {
                    records.push_back(rec);
                }
                pos = 0;
                continue;
            }
            if (pos + 1 < sizeof(line))
            {
                line[pos++] = static_cast<char>(ch);
            }
        }
        if (pos > 0)
        {
            line[pos] = '\0';
            SessionRecord rec{};
            if (parseSessionLine(line, rec))
            {
                records.push_back(rec);
            }
        }
        return records;
    }

    void formatCsvRow(const SessionRecord &rec, char *out, const std::size_t outSize)
    {
        std::snprintf(out, outSize, "%d,%d,%d,%u,%.1f,%d,%d\n",
                      rec.id, rec.elapsedSec, rec.distanceM, rec.strokes,
                      rec.avgSplitSec, rec.avgWatts, rec.avgSpm);
    }

    std::vector<SessionRecord> loadRecentSessions(const std::size_t maxCount, bool &fromSd)
    {
        fromSd = false;
        std::vector<SessionRecord> all;

        // 1. Try microSD first
        sdSpi.begin(sdSckPin, sdMisoPin, sdMosiPin, sdCsPin);
        SdFat sd;
        if (sd.begin(SdSpiConfig(sdCsPin, SHARED_SPI, SD_SCK_MHZ(10), &sdSpi)))
        {
            fromSd = true;
            if (sd.exists("/sessions.csv"))
            {
                FsFile rf = sd.open("/sessions.csv", O_RDONLY);
                all = readSessionsFromFile(rf);
                if (rf)
                {
                    rf.close();
                }
            }
            sd.end();
            sdSpi.end();
        }
        else
        {
            sd.end();
            sdSpi.end();

            // 2. Fallback to internal LittleFS flash
            if (LittleFS.begin(true) && LittleFS.exists("/sessions.csv"))
            {
                File rf = LittleFS.open("/sessions.csv", FILE_READ);
                all = readSessionsFromFile(rf);
                if (rf)
                {
                    rf.close();
                }
            }
        }

        if (all.size() > maxCount)
        {
            all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(all.size() - maxCount));
        }
        return all;
    }

    SaveResult saveSessionToSd(const DisplayState &state)
    {
        sdSpi.begin(sdSckPin, sdMisoPin, sdMosiPin, sdCsPin);
        SdFat sd;
        if (!sd.begin(SdSpiConfig(sdCsPin, SHARED_SPI, SD_SCK_MHZ(10), &sdSpi)))
        {
            sd.end();
            sdSpi.end();
            return {};
        }

        const char *path = "/sessions.csv";
        int nextId = 1;
        const bool hasFile = sd.exists(path);
        if (hasFile)
        {
            FsFile rf = sd.open(path, O_RDONLY);
            const auto existing = readSessionsFromFile(rf);
            if (rf)
            {
                rf.close();
            }
            if (!existing.empty())
            {
                nextId = existing.back().id + 1;
            }
        }

        FsFile wf = sd.open(path, O_WRITE | O_CREAT | O_APPEND);
        if (!wf)
        {
            sd.end();
            sdSpi.end();
            return {};
        }
        if (!hasFile)
        {
            wf.println("session,elapsed_s,distance_m,strokes,avg_split_s,avg_watts,avg_spm");
        }

        SessionRecord rec{
            .id = nextId,
            .elapsedSec = state.summaryElapsedSec,
            .distanceM = state.summaryDistM,
            .strokes = state.summaryStrokes,
            .avgSplitSec = state.summaryAvgSplitSec,
            .avgWatts = state.summaryAvgWatts,
            .avgSpm = state.summaryAvgSpm,
        };
        char line[96];
        formatCsvRow(rec, line, sizeof(line));
        wf.print(line);
        wf.sync();
        wf.close();
        sd.end(); // Cleanly unmount so card can be safely removed anytime
        sdSpi.end();

        Serial.printf("SESSION_SAVED,SD,%s", line);
        return {.sessionId = nextId, .onSd = true};
    }

    SaveResult saveSessionToFlash(const DisplayState &state)
    {
        static bool fsReady = false;
        if (!fsReady)
        {
            fsReady = LittleFS.begin(true);
        }
        if (!fsReady)
        {
            Serial.printf("SESSION_SAVE_ERROR,t=%d,d=%d,stk=%u,split=%.1f,w=%d,spm=%d\n",
                          state.summaryElapsedSec, state.summaryDistM, state.summaryStrokes,
                          state.summaryAvgSplitSec, state.summaryAvgWatts, state.summaryAvgSpm);
            return {};
        }

        const char *path = "/sessions.csv";
        std::vector<SessionRecord> records;
        if (LittleFS.exists(path))
        {
            File rf = LittleFS.open(path, FILE_READ);
            records = readSessionsFromFile(rf);
            if (rf)
            {
                rf.close();
            }
        }

        const int nextId = records.empty() ? 1 : (records.back().id + 1);
        records.push_back(SessionRecord{
            .id = nextId,
            .elapsedSec = state.summaryElapsedSec,
            .distanceM = state.summaryDistM,
            .strokes = state.summaryStrokes,
            .avgSplitSec = state.summaryAvgSplitSec,
            .avgWatts = state.summaryAvgWatts,
            .avgSpm = state.summaryAvgSpm,
        });

        // Keep strictly the last maxFlashSessions entries so internal flash never fills up
        if (records.size() > maxFlashSessions)
        {
            records.erase(records.begin(), records.begin() + static_cast<std::ptrdiff_t>(records.size() - maxFlashSessions));
        }

        File wf = LittleFS.open(path, FILE_WRITE);
        if (!wf)
        {
            return {};
        }
        wf.println("session,elapsed_s,distance_m,strokes,avg_split_s,avg_watts,avg_spm");
        char line[96];
        for (const auto &rec : records)
        {
            formatCsvRow(rec, line, sizeof(line));
            wf.print(line);
        }
        wf.close();

        formatCsvRow(records.back(), line, sizeof(line));
        Serial.printf("SESSION_SAVED,FLASH,%s", line);
        return {.sessionId = nextId, .onSd = false};
    }

    SaveResult saveSession(const DisplayState &state)
    {
        // Prefer microSD when inserted (unlimited); fall back to LittleFS flash (last 15 sessions).
        const auto sdRes = saveSessionToSd(state);
        if (sdRes.sessionId > 0)
        {
            return sdRes;
        }
        return saveSessionToFlash(state);
    }

    void drawStatsPage(const std::vector<SessionRecord> &sessions, const bool fromSd)
    {
        tft.fillScreen(colBg);

        // Header
        tft.setFont(&fonts::FreeSansBold12pt7b);
        tft.setTextDatum(textdatum_t::top_left);
        tft.setTextSize(1);
        tft.setTextColor(colAccent, colBg);
        tft.drawString("STATS", pad + 2, 4);

        tft.setFont(&fonts::Font0);
        tft.setTextDatum(textdatum_t::top_right);
        tft.setTextColor(colMuted, colBg);
        char tag[32];
        if (sessions.size() > 1)
        {
            std::snprintf(tag, sizeof(tag), "%s | LAST VS PREV %u", fromSd ? "SD" : "FLASH",
                          static_cast<unsigned>(sessions.size() - 1));
        }
        else
        {
            std::snprintf(tag, sizeof(tag), "%s | %u SAVED", fromSd ? "SD" : "FLASH",
                          static_cast<unsigned>(sessions.size()));
        }
        tft.drawString(tag, screenW - pad - 2, 11);

        tft.drawFastHLine(pad, 28, cardW, colBorder);

        if (sessions.empty())
        {
            tft.setFont(&fonts::FreeSansBold9pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colMuted, colBg);
            tft.drawString("No saved sessions yet", screenW / 2, 128);
            tft.setFont(&fonts::Font0);
            tft.drawString("Finish a workout and tap SAVE", screenW / 2, 152);
            tft.drawString("Flash keeps last 15 | SD unlimited", screenW / 2, 168);
        }
        else
        {
            const auto &last = sessions.back();
            const std::size_t prevCount = sessions.size() - 1;
            const bool hasAvg = prevCount > 0;

            float avgTime = 0.0F;
            float avgDist = 0.0F;
            float avgSplit = 0.0F;
            float avgWatts = 0.0F;
            float avgSpm = 0.0F;
            int splitSamples = 0;

            for (std::size_t i = 0; i < prevCount; ++i)
            {
                avgTime += static_cast<float>(sessions[i].elapsedSec);
                avgDist += static_cast<float>(sessions[i].distanceM);
                avgWatts += static_cast<float>(sessions[i].avgWatts);
                avgSpm += static_cast<float>(sessions[i].avgSpm);
                if (sessions[i].avgSplitSec > 0.0F)
                {
                    avgSplit += sessions[i].avgSplitSec;
                    ++splitSamples;
                }
            }
            if (hasAvg)
            {
                const float denom = static_cast<float>(prevCount);
                avgTime /= denom;
                avgDist /= denom;
                avgWatts /= denom;
                avgSpm /= denom;
                if (splitSamples > 0)
                {
                    avgSplit /= static_cast<float>(splitSamples);
                }
            }

            // Comparison card
            constexpr int tblY = 34;
            constexpr int tblH = 172;
            tft.fillRoundRect(pad, tblY, cardW, tblH, 6, colCard);
            tft.drawRoundRect(pad, tblY, cardW, tblH, 6, colBorder);

            // Column headers
            tft.setFont(&fonts::Font0);
            tft.setTextColor(colMuted, colCard);
            tft.setTextDatum(textdatum_t::top_left);
            std::snprintf(tag, sizeof(tag), "#%d", last.id);
            tft.drawString(tag, pad + 8, tblY + 7);
            tft.setTextDatum(textdatum_t::top_right);
            tft.drawString("LAST", 118, tblY + 7);
            tft.drawString("AVG", 172, tblY + 7);
            tft.drawString("DIFF", 228, tblY + 7);
            tft.drawFastHLine(pad + 6, tblY + 20, cardW - 12, colBorder);

            auto drawCompRow = [&](const int rowIdx, const char *label, const char *lastStr, const char *avgStr,
                                   const char *diffStr, const std::uint16_t diffCol)
            {
                const int y = tblY + 37 + rowIdx * 28;
                tft.setFont(&fonts::Font0);
                tft.setTextDatum(textdatum_t::middle_left);
                tft.setTextColor(colMuted, colCard);
                tft.drawString(label, pad + 8, y);

                tft.setFont(&fonts::FreeSansBold9pt7b);
                tft.setTextDatum(textdatum_t::middle_right);
                tft.setTextColor(colText, colCard);
                tft.drawString(lastStr, 118, y);

                tft.setFont(&fonts::Font0);
                tft.setTextColor(colMuted, colCard);
                tft.drawString(hasAvg ? avgStr : "--", 172, y);

                tft.setTextColor(hasAvg ? diffCol : colMuted, colCard);
                tft.drawString(hasAvg ? diffStr : "--", 228, y);

                if (rowIdx < 4)
                {
                    tft.drawFastHLine(pad + 8, y + 14, cardW - 16, 0x18E3);
                }
            };

            char lastBuf[16];
            char avgBuf[16];
            char diffBuf[16];

            // 0: TIME
            formatElapsed(last.elapsedSec, lastBuf, sizeof(lastBuf));
            formatElapsed(static_cast<int>(std::lround(avgTime)), avgBuf, sizeof(avgBuf));
            const int dTime = last.elapsedSec - static_cast<int>(std::lround(avgTime));
            std::snprintf(diffBuf, sizeof(diffBuf), "%+ds", dTime);
            drawCompRow(0, "TIME", lastBuf, avgBuf, diffBuf, dTime >= 0 ? colForce : colBleWait);

            // 1: DISTANCE
            std::snprintf(lastBuf, sizeof(lastBuf), "%d", last.distanceM);
            std::snprintf(avgBuf, sizeof(avgBuf), "%d", static_cast<int>(std::lround(avgDist)));
            const int dDist = last.distanceM - static_cast<int>(std::lround(avgDist));
            std::snprintf(diffBuf, sizeof(diffBuf), "%+d", dDist);
            drawCompRow(1, "DIST m", lastBuf, avgBuf, diffBuf, dDist >= 0 ? colForce : colBleWait);

            // 2: AVG SPLIT (lower = faster = green!)
            formatSplit(last.avgSplitSec, lastBuf, sizeof(lastBuf));
            formatSplit(avgSplit, avgBuf, sizeof(avgBuf));
            const float dSplit = last.avgSplitSec - avgSplit;
            if (last.avgSplitSec > 0.0F && avgSplit > 0.0F)
            {
                std::snprintf(diffBuf, sizeof(diffBuf), "%+.1fs", dSplit);
            }
            else
            {
                std::snprintf(diffBuf, sizeof(diffBuf), "--");
            }
            drawCompRow(2, "SPLIT", lastBuf, avgBuf, diffBuf, dSplit <= 0.0F ? colForce : colBatLow);

            // 3: AVG WATTS (higher = better = green)
            std::snprintf(lastBuf, sizeof(lastBuf), "%d", last.avgWatts);
            std::snprintf(avgBuf, sizeof(avgBuf), "%d", static_cast<int>(std::lround(avgWatts)));
            const int dWatts = last.avgWatts - static_cast<int>(std::lround(avgWatts));
            std::snprintf(diffBuf, sizeof(diffBuf), "%+dW", dWatts);
            drawCompRow(3, "WATTS", lastBuf, avgBuf, diffBuf, dWatts >= 0 ? colForce : colBatLow);

            // 4: AVG SPM
            std::snprintf(lastBuf, sizeof(lastBuf), "%d", last.avgSpm);
            std::snprintf(avgBuf, sizeof(avgBuf), "%d", static_cast<int>(std::lround(avgSpm)));
            const int dSpm = last.avgSpm - static_cast<int>(std::lround(avgSpm));
            std::snprintf(diffBuf, sizeof(diffBuf), "%+d", dSpm);
            drawCompRow(4, "SPM", lastBuf, avgBuf, diffBuf, colAccent);

            // Trend bar chart: Avg Watts across last sessions (latest highlighted in cyan/green)
            constexpr int chartY = 212;
            constexpr int chartH = 70;
            tft.fillRoundRect(pad, chartY, cardW, chartH, 6, colCard);
            tft.drawRoundRect(pad, chartY, cardW, chartH, 6, colBorder);
            tft.setFont(&fonts::Font0);
            tft.setTextDatum(textdatum_t::top_left);
            tft.setTextColor(colMuted, colCard);
            tft.drawString("WATTS TREND (LAST = CYAN)", pad + 8, chartY + 5);

            int maxW = 10;
            for (const auto &s : sessions)
            {
                maxW = std::max(maxW, s.avgWatts);
            }

            const int plotX = pad + 8;
            const int plotY = chartY + 18;
            const int plotW = cardW - 16;
            const int plotH = chartH - 24;
            const int count = static_cast<int>(sessions.size());
            const int gap = 3;
            const int barW = std::max(6, (plotW - gap * (count - 1)) / std::max(1, count));
            const int totalW = count * barW + (count - 1) * gap;
            const int startX = plotX + (plotW - totalW) / 2;

            for (int i = 0; i < count; ++i)
            {
                const int watts = sessions[i].avgWatts;
                const int h = watts > 0 ? std::max(3, (watts * plotH) / maxW) : 2;
                const int bx = startX + i * (barW + gap);
                const int by = plotY + plotH - h;
                const bool isLast = (i == count - 1);
                tft.fillRoundRect(bx, by, barW, h, 2, isLast ? colAccent : colBorder);
            }
        }

        // Full-width BACK button
        tft.fillRoundRect(pad, btnY, cardW, btnH, 5, colSaveBtn);
        tft.drawRoundRect(pad, btnY, cardW, btnH, 5, colAccent);
        tft.setFont(&fonts::FreeSansBold9pt7b);
        tft.setTextDatum(textdatum_t::middle_center);
        tft.setTextColor(colText, colSaveBtn);
        tft.setTextSize(1);
        tft.drawString("BACK", screenW / 2, btnY + btnH / 2);
    }

    void resetWorkoutState(DisplayState &state, const DisplayService::Snapshot &snap, const unsigned long long nowMs,
                           float &currentSplitSec, int &currentSpm, std::size_t &lastForceCount)
    {
        state.baseDistanceMeters = snap.distanceMeters;
        state.baseStrokeCount = snap.strokeCount;
        state.workoutStartMs = nowMs;
        state.lastActivityMs = nowMs;
        state.workoutActive = false;
        state.summaryOpen = false;
        state.lastPowerStrokeCount = snap.strokeCount;
        state.powerSumWatts = 0.0F;
        state.powerSampleCount = 0U;
        state.lastActivityImpulseUs = snap.lastImpulseTimeUs;
        state.lastActivityStrokeCount = snap.strokeCount;
        state.lastActivityDistM = 0;

        state.shownSplitSec = -1.0F;
        state.shownWatts = -1;
        state.shownSpm = -1;
        state.shownDistanceM = -1;
        state.shownElapsedSec = -1;
        state.shownStrokeCount = -1;
        state.shownDrag = -1;
        state.bleInit = false;
        state.batInit = false;
        currentSplitSec = 0.0F;
        currentSpm = 0;
        lastForceCount = 9999;
    }

    void invalidateDashboard(DisplayState &state, std::size_t &lastForceCount)
    {
        state.shownSplitSec = -1.0F;
        state.shownWatts = -1;
        state.shownSpm = -1;
        state.shownDistanceM = -1;
        state.shownElapsedSec = -1;
        state.shownStrokeCount = -1;
        state.shownDrag = -1;
        state.bleInit = false;
        state.batInit = false;
        lastForceCount = 9999;
    }

    void drawBleBadge(const bool connected)
    {
        // Crisp Bluetooth rune icon (orange = advertising/waiting, green = connected)
        constexpr int areaX = 212;
        constexpr int areaW = 22;
        constexpr int cx = 222;
        constexpr int cy = 11;
        const std::uint16_t color = connected ? colBleOn : colBleWait;

        tft.fillRect(areaX, 2, areaW, 18, colBg);

        // Vertical spine (2 px wide for crispness)
        tft.drawLine(cx, cy - 7, cx, cy + 7, color);
        tft.drawLine(cx + 1, cy - 6, cx + 1, cy + 6, color);
        // Upper triangle + bottom-left tail
        tft.drawLine(cx + 1, cy - 7, cx + 6, cy - 3, color);
        tft.drawLine(cx + 6, cy - 3, cx - 4, cy + 4, color);
        // Lower triangle + top-left tail
        tft.drawLine(cx + 1, cy + 7, cx + 6, cy + 3, color);
        tft.drawLine(cx + 6, cy + 3, cx - 4, cy - 4, color);
    }

    void drawForceCurve(const DisplayService::Snapshot &snap, const int dragFactor)
    {
        const int gx = pad + 4;
        const int gy = curveY + 16;
        const int gw = cardW - 8;
        const int gh = curveH - 20;

        tft.fillRect(gx, gy, gw, gh, colCard);

        // Drag factor & stroke count tag in top-right of force curve card
        char meta[24];
        std::snprintf(meta, sizeof(meta), "STK:%u DF:%d", snap.strokeCount, dragFactor);
        tft.fillRect(pad + 86, curveY + 3, cardW - 92, 11, colCard);
        tft.setFont(&fonts::Font0);
        tft.setTextDatum(textdatum_t::top_right);
        tft.setTextColor(colMuted, colCard);
        tft.setTextSize(1);
        tft.drawString(meta, pad + cardW - 6, curveY + 5);

        if (snap.forceCount < 2)
        {
            tft.drawFastHLine(gx, gy + gh - 2, gw, colBorder);
            return;
        }

        float maxForce = 1.0F;
        for (std::size_t i = 0; i < snap.forceCount; ++i)
        {
            maxForce = std::max(maxForce, snap.forceSamples[i]);
        }

        int prevPx = gx;
        int prevPy = gy + gh - 2;
        for (std::size_t i = 0; i < snap.forceCount; ++i)
        {
            const float nx = static_cast<float>(i) / static_cast<float>(snap.forceCount - 1);
            const float ny = std::clamp(snap.forceSamples[i] / maxForce, 0.0F, 1.0F);
            const int px = gx + static_cast<int>(nx * static_cast<float>(gw - 1));
            const int py = gy + gh - 2 - static_cast<int>(ny * static_cast<float>(gh - 3));
            if (i > 0)
            {
                tft.drawLine(prevPx, prevPy, px, py, colForce);
            }
            prevPx = px;
            prevPy = py;
        }
    }
}

DisplayService::Snapshot DisplayService::sharedSnapshot{};

void DisplayService::begin()
{
    xTaskCreatePinnedToCore(
        taskEntry,
        "DisplayTask",
        6144,
        this,
        1,
        nullptr,
        0);
}

void DisplayService::updateSnapshot(const RowingDataModels::RowingMetrics &metrics, const unsigned long lastImpulseTimeUs, const bool bleConnected)
{
    portENTER_CRITICAL(&snapshotMux);
    sharedSnapshot.distanceMeters = static_cast<float>(metrics.distance) / 100.0F;
    sharedSnapshot.lastRevTimeUs = metrics.lastRevTime;
    sharedSnapshot.lastStrokeTimeUs = metrics.lastStrokeTime;
    sharedSnapshot.strokeCount = metrics.strokeCount;
    sharedSnapshot.powerWatts = static_cast<unsigned short>(std::max<long>(0, std::lround(metrics.avgStrokePower)));
    sharedSnapshot.dragFactor = static_cast<unsigned short>(std::max<long>(0, std::lround(metrics.dragCoefficient * 1e6)));
    sharedSnapshot.lastImpulseTimeUs = static_cast<unsigned int>(lastImpulseTimeUs);
    sharedSnapshot.bleConnected = bleConnected;

    const std::size_t count = std::min(metrics.driveHandleForces.size(), maxForceSamples);
    sharedSnapshot.forceCount = count;
    if (count > 0)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            sharedSnapshot.forceSamples[i] = metrics.driveHandleForces[i];
        }
    }
    portEXIT_CRITICAL(&snapshotMux);
}

void DisplayService::setBacklight(const bool enabled)
{
    backlightEnabled = enabled;
    tft.setBrightness(enabled ? 220 : 0);
}

void DisplayService::taskEntry(void *param)
{
    static_cast<DisplayService *>(param)->runTask();
}

void DisplayService::runTask()
{
    tft.init();
    tft.setRotation(DISPLAY_ROTATION);
    tft.setBrightness(220);
    pinMode(batteryAdcPin, INPUT);
    pinMode(audioEnablePin, OUTPUT);
    digitalWrite(audioEnablePin, HIGH); // Keep FM8002E muted until needed

    drawSplash();

    drawStaticDashboard();

    DisplayState state{};
    Snapshot snap{};
    std::size_t lastForceCount = 9999;
    unsigned short lastStrokeForCurve = 0xFFFF;
    float currentSplitSec = 0.0F;
    int currentSpm = 0;
    char buf[24];

    for (;;)
    {
        if (!backlightEnabled)
        {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // Copy latest rowing snapshot atomically
        portENTER_CRITICAL(&snapshotMux);
        snap = sharedSnapshot;
        portEXIT_CRITICAL(&snapshotMux);

        const auto nowMs = static_cast<std::uint64_t>(millis());

        // Touch handling
        uint16_t tx = 0;
        uint16_t ty = 0;
        const bool touched = tft.getTouch(&tx, &ty) > 0;
        if (touched)
        {
            state.lastTouchMs = static_cast<std::uint32_t>(nowMs);
        }

        // If STATS page is open, wait for BACK tap or new rowing activity
        if (state.statsOpen)
        {
            const bool resumedByRowing = (snap.lastImpulseTimeUs != state.statsOpenImpulseUs) ||
                                         (snap.strokeCount > state.statsOpenStrokeCount);
            const bool tappedBack = touched && tx >= pad && tx <= pad + cardW &&
                                    ty >= btnY && ty <= btnY + btnH;

            if (resumedByRowing || tappedBack)
            {
                state.statsOpen = false;
                drawStaticDashboard();
                invalidateDashboard(state, lastForceCount);
                if (tappedBack)
                {
                    vTaskDelay(pdMS_TO_TICKS(250));
                }
            }
            vTaskDelay(pdMS_TO_TICKS(80));
            continue;
        }

        // If summary popup is currently open, handle RESUME, SAVE, or auto-resume on rowing
        if (state.summaryOpen)
        {
            const bool resumedByRowing = (snap.lastImpulseTimeUs != state.pauseImpulseUs) ||
                                         (snap.strokeCount > state.pauseStrokeCount);
            const bool tappedResume = touched && tx >= resumeBtnX && tx <= resumeBtnX + resumeBtnW &&
                                      ty >= popBtnY && ty <= popBtnY + popBtnH;
            const bool tappedSave = touched && tx >= saveBtnX && tx <= saveBtnX + saveBtnW &&
                                    ty >= popBtnY && ty <= popBtnY + popBtnH;

            if (resumedByRowing || tappedResume)
            {
                const unsigned long long pausedDurationMs = nowMs > state.pauseOpenedAtMs ? (nowMs - state.pauseOpenedAtMs) : 0ULL;
                state.workoutStartMs += pausedDurationMs;
                state.lastActivityMs = nowMs;
                state.lastActivityImpulseUs = snap.lastImpulseTimeUs;
                state.lastActivityStrokeCount = snap.strokeCount;
                state.summaryOpen = false;
                drawStaticDashboard();
                invalidateDashboard(state, lastForceCount);
                // Wait briefly so a held finger doesn't trigger buttons underneath
                if (tappedResume)
                {
                    vTaskDelay(pdMS_TO_TICKS(250));
                }
            }
            else if (tappedSave)
            {
                const auto saved = saveSession(state);
                const bool ok = saved.sessionId > 0;
                tft.fillRoundRect(popX + 16, popY + 95, popW - 32, 56, 8, ok ? colResumeBtn : colBatMid);
                tft.drawRoundRect(popX + 16, popY + 95, popW - 32, 56, 8, colText);
                tft.setFont(&fonts::FreeSansBold12pt7b);
                tft.setTextDatum(textdatum_t::middle_center);
                tft.setTextColor(colText, ok ? colResumeBtn : colBatMid);
                tft.setTextSize(1);
                if (ok)
                {
                    std::snprintf(buf, sizeof(buf), "%s #%d", saved.onSd ? "SD" : "FLASH", saved.sessionId);
                    tft.drawString(buf, popX + popW / 2, popY + 123);
                }
                else
                {
                    tft.drawString("SAVE ERR", popX + popW / 2, popY + 123);
                }
                vTaskDelay(pdMS_TO_TICKS(1400));

                resetWorkoutState(state, snap, nowMs, currentSplitSec, currentSpm, lastForceCount);
                drawStaticDashboard();
            }

            vTaskDelay(pdMS_TO_TICKS(80));
            continue;
        }

        // Bottom buttons on live dashboard: RESET (left) + STATS (right)
        if (touched && tx >= statsBtnX && tx <= statsBtnX + statsBtnW && ty >= btnY && ty <= btnY + btnH)
        {
            bool fromSd = false;
            const auto recent = loadRecentSessions(statsPrevWindow + 1, fromSd);
            state.statsOpen = true;
            state.statsOpenImpulseUs = snap.lastImpulseTimeUs;
            state.statsOpenStrokeCount = snap.strokeCount;
            drawStatsPage(recent, fromSd);
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (touched && tx >= resetBtnX && tx <= resetBtnX + resetBtnW && ty >= btnY && ty <= btnY + btnH && !state.resetFlash)
        {
            resetWorkoutState(state, snap, nowMs, currentSplitSec, currentSpm, lastForceCount);
            state.resetFlash = true;
            tft.fillRoundRect(resetBtnX, btnY, resetBtnW, btnH, 5, colResetActive);
            tft.setFont(&fonts::FreeSansBold9pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colText, colResetActive);
            tft.setTextSize(1);
            tft.drawString("RESET!", resetBtnX + resetBtnW / 2, btnY + btnH / 2);
        }
        else if (state.resetFlash && nowMs - state.lastTouchMs > 250)
        {
            state.resetFlash = false;
            tft.fillRoundRect(resetBtnX, btnY, resetBtnW, btnH, 5, colResetBtn);
            tft.drawRoundRect(resetBtnX, btnY, resetBtnW, btnH, 5, colBorder);
            tft.setFont(&fonts::FreeSansBold9pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colText, colResetBtn);
            tft.setTextSize(1);
            tft.drawString("RESET", resetBtnX + resetBtnW / 2, btnY + btnH / 2);
        }

        // Displayed workout totals
        const float shownDistF = std::max(0.0F, snap.distanceMeters - state.baseDistanceMeters);
        const int shownDistM = static_cast<int>(std::lround(shownDistF));
        const unsigned short shownStrokes = snap.strokeCount >= state.baseStrokeCount
                                                ? static_cast<unsigned short>(snap.strokeCount - state.baseStrokeCount)
                                                : 0U;

        // Track active session power average on each newly completed stroke
        if (snap.strokeCount > state.lastPowerStrokeCount)
        {
            state.lastPowerStrokeCount = snap.strokeCount;
            if (snap.powerWatts > 0)
            {
                state.powerSumWatts += static_cast<float>(snap.powerWatts);
                ++state.powerSampleCount;
            }
        }

        // Detect movement / activity
        const bool hadActivity = (shownDistM > state.lastActivityDistM) ||
                                 (snap.strokeCount > state.lastActivityStrokeCount) ||
                                 (snap.lastImpulseTimeUs != state.lastActivityImpulseUs && (shownDistM > 0 || shownStrokes > 0));
        if (hadActivity)
        {
            state.lastActivityDistM = shownDistM;
            state.lastActivityStrokeCount = snap.strokeCount;
            state.lastActivityImpulseUs = snap.lastImpulseTimeUs;
            state.lastActivityMs = nowMs;

            if (!state.workoutActive)
            {
                state.workoutActive = true;
                state.workoutStartMs = nowMs;
            }
        }

        // Auto-detect end of exercise after idlePauseMs with no strokes/impulses
        if (state.workoutActive && (nowMs - state.lastActivityMs >= idlePauseMs))
        {
            state.summaryOpen = true;
            state.pauseOpenedAtMs = nowMs;
            state.pauseImpulseUs = snap.lastImpulseTimeUs;
            state.pauseStrokeCount = snap.strokeCount;

            const unsigned long long activeMs = state.lastActivityMs > state.workoutStartMs ? (state.lastActivityMs - state.workoutStartMs) : 0ULL;
            state.summaryElapsedSec = std::max(1, static_cast<int>(activeMs / 1000ULL));
            state.summaryDistM = shownDistM;
            state.summaryStrokes = shownStrokes;
            state.summaryAvgSplitSec = shownDistM > 0 ? (500.0F * static_cast<float>(state.summaryElapsedSec) / static_cast<float>(shownDistM)) : 0.0F;
            state.summaryAvgWatts = state.powerSampleCount > 0U ? static_cast<int>(std::lround(state.powerSumWatts / static_cast<float>(state.powerSampleCount))) : 0;
            state.summaryAvgSpm = state.summaryElapsedSec > 0 ? static_cast<int>(std::lround(static_cast<float>(shownStrokes) * 60.0F / static_cast<float>(state.summaryElapsedSec))) : 0;

            drawSummaryPopup(state);
            playEndBeep();
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        const int elapsedSec = state.workoutActive ? static_cast<int>((nowMs - state.workoutStartMs) / 1000ULL) : 0;

        // Compute 500m split & SPM from deltas (matching base-metrics.service.cpp formulas)
        if (snap.lastRevTimeUs > state.prevRevTimeUs && snap.distanceMeters > state.prevDistanceMeters)
        {
            const float revTimeDeltaSec = static_cast<float>(snap.lastRevTimeUs - state.prevRevTimeUs) / 1e6F;
            const float distDeltaM = snap.distanceMeters - state.prevDistanceMeters;
            if (distDeltaM > 0.05F && revTimeDeltaSec > 0.0F)
            {
                currentSplitSec = 500.0F * (revTimeDeltaSec / distDeltaM);
            }
            state.prevRevTimeUs = snap.lastRevTimeUs;
            state.prevDistanceMeters = snap.distanceMeters;
        }

        if (snap.lastStrokeTimeUs > state.prevStrokeTimeUs && snap.strokeCount > state.prevStrokeCount)
        {
            const float strokeTimeDeltaMin = static_cast<float>(snap.lastStrokeTimeUs - state.prevStrokeTimeUs) / 60e6F;
            if (strokeTimeDeltaMin > 0.0F)
            {
                currentSpm = static_cast<int>(std::lround(static_cast<float>(snap.strokeCount - state.prevStrokeCount) / strokeTimeDeltaMin));
            }
            state.prevStrokeTimeUs = snap.lastStrokeTimeUs;
            state.prevStrokeCount = snap.strokeCount;
        }

        // BLE badge
        if (!state.bleInit || state.shownBle != snap.bleConnected)
        {
            state.bleInit = true;
            state.shownBle = snap.bleConnected;
            drawBleBadge(snap.bleConnected);
        }

        // Battery / plugged-in indicator (sampled every 1.5 s)
        if (!state.batInit || nowMs - state.lastBatReadMs >= 1500ULL)
        {
            state.lastBatReadMs = static_cast<std::uint32_t>(nowMs);
            const int pinMv = readBatteryPinMv();
            const float batV = (static_cast<float>(pinMv) / 1000.0F) * batteryDividerRatio;
            const bool plugged = state.batInit
                                     ? (state.shownPlugged ? batV >= batteryPluggedOffV : batV >= batteryPluggedOnV)
                                     : (batV >= batteryPluggedOnV);
            const int pct = std::clamp(
                static_cast<int>(std::lround((batV - batteryMinV) / (batteryMaxV - batteryMinV) * 100.0F)),
                0,
                100);

            if (!state.batInit || pct != state.shownBatPct || plugged != state.shownPlugged)
            {
                state.batInit = true;
                state.shownBatPct = pct;
                state.shownPlugged = plugged;
                drawBatteryIcon(pct, plugged);
            }
        }

        // Split /500m (large center hero)
        if (std::fabs(currentSplitSec - state.shownSplitSec) >= 0.05F || state.shownSplitSec < 0.0F)
        {
            state.shownSplitSec = currentSplitSec;
            formatSplit(currentSplitSec, buf, sizeof(buf));
            tft.fillRect(pad + 6, splitY + 18, cardW - 12, splitH - 22, colCard);
            tft.setFont(&fonts::FreeSansBold24pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colAccent, colCard);
            tft.setTextSize(1);
            tft.drawString(buf, screenW / 2, splitY + 46);
        }

        // Watts
        if (static_cast<int>(snap.powerWatts) != state.shownWatts)
        {
            state.shownWatts = snap.powerWatts;
            std::snprintf(buf, sizeof(buf), "%u", snap.powerWatts);
            tft.fillRect(pad + 6, row2Y + 18, halfW - 12, row2H - 22, colCard);
            tft.setFont(&fonts::FreeSansBold12pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colText, colCard);
            tft.setTextSize(1);
            tft.drawString(buf, pad + halfW / 2, row2Y + 35);
        }

        // SPM
        if (currentSpm != state.shownSpm)
        {
            state.shownSpm = currentSpm;
            std::snprintf(buf, sizeof(buf), "%d", currentSpm);
            tft.fillRect(rightX + 6, row2Y + 18, halfW - 12, row2H - 22, colCard);
            tft.setFont(&fonts::FreeSansBold12pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colText, colCard);
            tft.setTextSize(1);
            tft.drawString(buf, rightX + halfW / 2, row2Y + 35);
        }

        // Distance (m)
        if (shownDistM != state.shownDistanceM)
        {
            state.shownDistanceM = shownDistM;
            std::snprintf(buf, sizeof(buf), "%d", shownDistM);
            tft.fillRect(pad + 6, row3Y + 18, halfW - 12, row3H - 22, colCard);
            tft.setFont(&fonts::FreeSansBold12pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colText, colCard);
            tft.setTextSize(1);
            tft.drawString(buf, pad + halfW / 2, row3Y + 35);
        }

        // Elapsed Time
        if (elapsedSec != state.shownElapsedSec)
        {
            state.shownElapsedSec = elapsedSec;
            formatElapsed(elapsedSec, buf, sizeof(buf));
            tft.fillRect(rightX + 6, row3Y + 18, halfW - 12, row3H - 22, colCard);
            tft.setFont(&fonts::FreeSansBold12pt7b);
            tft.setTextDatum(textdatum_t::middle_center);
            tft.setTextColor(colText, colCard);
            tft.setTextSize(1);
            tft.drawString(buf, rightX + halfW / 2, row3Y + 35);
        }

        // Force curve & stroke/drag metadata
        if (snap.forceCount != lastForceCount || snap.strokeCount != lastStrokeForCurve || static_cast<int>(snap.dragFactor) != state.shownDrag || static_cast<int>(shownStrokes) != state.shownStrokeCount)
        {
            lastForceCount = snap.forceCount;
            lastStrokeForCurve = snap.strokeCount;
            state.shownDrag = snap.dragFactor;
            state.shownStrokeCount = shownStrokes;

            Snapshot displaySnap = snap;
            displaySnap.strokeCount = shownStrokes;
            drawForceCurve(displaySnap, snap.dragFactor);
        }

        vTaskDelay(pdMS_TO_TICKS(100)); // ~10 Hz refresh on Core 0
    }
}

#endif
