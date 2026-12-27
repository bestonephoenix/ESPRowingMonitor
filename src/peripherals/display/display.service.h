#pragma once

#include "../../utils/configuration.h"

#if defined(ENABLE_DISPLAY) && ENABLE_DISPLAY

#include <array>
#include <cstddef>

#include "../../rower/stroke.model.h"

class DisplayService final
{
public:
    static constexpr std::size_t maxForceSamples = 120;

    struct Snapshot
    {
        float distanceMeters = 0.0F;
        unsigned long long lastRevTimeUs = 0ULL;
        unsigned long long lastStrokeTimeUs = 0ULL;
        unsigned short strokeCount = 0U;
        unsigned short powerWatts = 0U;
        unsigned short dragFactor = 0U;
        unsigned int lastImpulseTimeUs = 0U;
        bool bleConnected = false;
        std::size_t forceCount = 0;
        std::array<float, maxForceSamples> forceSamples{};
    };

    void begin();
    void updateSnapshot(const RowingDataModels::RowingMetrics &metrics, unsigned long lastImpulseTimeUs, bool bleConnected);
    void setBacklight(bool enabled);

private:
    static void taskEntry(void *param);
    void runTask();

    static Snapshot sharedSnapshot;
};

#endif
