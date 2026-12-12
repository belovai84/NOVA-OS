#include "wake.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

enum { BANDS = 10, STEPS = 20, SAMPLES = 3, FRAME_MAX = 80, FRAME_MIN = 20 };
enum { UNTRAINED, SAMPLE_1, SAMPLE_2, SAMPLE_3, TRAINED, RETRY };
typedef int8_t phrase_t[STEPS][BANDS];

static struct {
    uint32_t version;
    phrase_t examples[SAMPLES];
    unsigned threshold;
    uint8_t durations[SAMPLES];
} model;
static atomic_int state;
static atomic_int enrollment_command;
static atomic_uint hits;
static atomic_int sensitivity = NOVA_WAKE_MEDIUM;
static int8_t frames[FRAME_MAX][BANDS];
static unsigned frame_count, quiet_count, noise = 32;
static unsigned enrolled;
static bool waiting_for_quiet;
static int64_t last_hit;

static bool calibrate(void);

void nova_wake_reset_capture(void)
{
    frame_count = 0;
    quiet_count = 0;
    waiting_for_quiet = false;
}

static bool persist(bool write)
{
    nvs_handle_t handle;
    if (nvs_open("nova_user", write ? NVS_READWRITE : NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    const size_t legacy_size = offsetof(__typeof__(model), durations);
    size_t size = sizeof(model);
    esp_err_t err;
    if (write) {
        err = nvs_set_blob(handle, "wake_v1", &model, size);
        if (err == ESP_OK) err = nvs_commit(handle);
    } else {
        memset(&model, 0, sizeof(model));
        err = nvs_get_blob(handle, "wake_v1", &model, &size);
        if (err == ESP_OK && size != sizeof(model) && size != legacy_size) err = ESP_FAIL;
    }
    nvs_close(handle);
    if (err != ESP_OK) return false;
    if (write) return true;
    if (model.version == 1) return size == legacy_size && model.threshold >= 10 && model.threshold <= 20;
    return model.version == 2 && size == sizeof(model) && calibrate();
}

void nova_wake_init(void)
{
    if (persist(false)) {
        state = TRAINED;
    }
}

void nova_wake_set_sensitivity(nova_wake_sensitivity_t level)
{
    if (level >= NOVA_WAKE_LOW && level <= NOVA_WAKE_HIGH) sensitivity = level;
}

nova_wake_sensitivity_t nova_wake_sensitivity(void)
{
    return sensitivity;
}

void nova_wake_begin(void)
{
    enrollment_command = 1;
    state = SAMPLE_1;
}

void nova_wake_cancel(void)
{
    int current = state;
    if (current >= SAMPLE_1 && current <= SAMPLE_3) {
        enrollment_command = 2;
        state = UNTRAINED;
    }
}

bool nova_wake_active(void)
{
    int current = state;
    return enrollment_command || (current >= SAMPLE_1 && current <= TRAINED);
}

bool nova_wake_trained(void)
{
    return state == TRAINED;
}

unsigned nova_wake_hits(void)
{
    return hits;
}

const char *nova_wake_status(void)
{
    switch (state) {
    case SAMPLE_1: return "Säg Hej Nova (1/3)";
    case SAMPLE_2: return "Säg Hej Nova (2/3)";
    case SAMPLE_3: return "Säg Hej Nova (3/3)";
    case TRAINED: return "Hej Nova: tränad";
    case RETRY: return "För olika prov. Försök igen.";
    default: return "Hej Nova: behöver tränas";
    }
}

static int log_level(uint64_t energy)
{
    if (!energy) return 0;
    int bit = 63 - __builtin_clzll(energy);
    unsigned fraction = bit >= 3 ? (energy >> (bit - 3)) & 7 : 0;
    return 8 * bit + fraction;
}

static void feature(const int16_t *pcm, size_t count, int8_t *output)
{
    static const int coeff[BANDS] = {32138, 31164, 29758, 27246, 23170,
                                     17121, 8895, -2571, -14876, -26510};
    int bands[BANDS];
    int sum = 0;
    for (unsigned band = 0; band < BANDS; ++band) {
        int32_t previous = 0, older = 0;
        for (size_t i = 1; i < count; i += 2) {
            int32_t sample = ((int32_t)pcm[i] + pcm[i - 1]) / 8;
            int32_t current = sample + (int32_t)(((int64_t)coeff[band] * previous) >> 14) - older;
            older = previous;
            previous = current;
        }
        int64_t energy = (int64_t)previous * previous + (int64_t)older * older
                       - (int64_t)coeff[band] * previous / 16384 * older;
        bands[band] = log_level(energy > 0 ? (uint64_t)energy : 0);
        sum += bands[band];
    }
    int average = sum / BANDS;
    for (unsigned band = 0; band < BANDS; ++band) {
        int relative = bands[band] - average;
        output[band] = relative < -100 ? -100 : relative > 100 ? 100 : relative;
    }
}

static unsigned score_sum(const phrase_t a, const phrase_t b)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < STEPS; ++i) {
        unsigned best = UINT32_MAX;
        unsigned first = i ? i - 1 : i;
        unsigned last = i + 1 < STEPS ? i + 1 : i;
        for (unsigned j = first; j <= last; ++j) {
            unsigned score = 0;
            for (unsigned k = 0; k < BANDS; ++k) score += abs(a[i][k] - b[j][k]);
            if (score < best) best = score;
        }
        sum += best;
    }
    return sum;
}

static bool calibrate(void)
{
    unsigned smallest = UINT32_MAX, largest = 0, sum = 0;
    for (unsigned i = 0; i < SAMPLES; ++i) {
        for (unsigned j = i + 1; j < SAMPLES; ++j) {
            const unsigned steps_bands = STEPS * BANDS;
            unsigned forward = score_sum(model.examples[i], model.examples[j]) / steps_bands;
            unsigned reverse = score_sum(model.examples[j], model.examples[i]) / steps_bands;
            unsigned score = (forward + reverse + 1) / 2;
            sum += score;
            if (score < smallest) smallest = score;
            if (score > largest) largest = score;
        }
    }
    unsigned median = sum - smallest - largest;
    if (smallest > 16 || median > 19) return false;
    model.threshold = median < 9 ? 10 : median + 1;
    return true;
}

static void complete(unsigned length)
{
    phrase_t phrase;
    for (unsigned i = 0; i < STEPS; ++i) {
        memcpy(phrase[i], frames[i * (length - 1) / (STEPS - 1)], BANDS);
    }
    if (state >= SAMPLE_1 && state <= SAMPLE_3 && enrolled < SAMPLES) {
        model.durations[enrolled] = length;
        memcpy(model.examples[enrolled++], phrase, sizeof(phrase));
        if (enrolled < SAMPLES) {
            state = SAMPLE_1 + enrolled;
            return;
        }
        if (!calibrate()) {
            state = RETRY;
            return;
        }
        model.version = 2;
        if (persist(true)) state = TRAINED;
        else state = RETRY;
    } else if (state == TRAINED) {
        static const int closest_margin[] = {-2, -1, 1};
        const unsigned scale = 2 * STEPS * BANDS;
        nova_wake_sensitivity_t level = nova_wake_sensitivity();
        unsigned closest_limit = (model.threshold + closest_margin[level]) * scale;
        unsigned support_limit = (model.threshold + 1 + level) * scale;
        unsigned matches = 0;
        unsigned closest = UINT32_MAX;
        for (unsigned i = 0; i < SAMPLES; ++i) {
            unsigned sample_length = model.durations[i];
            unsigned tolerance = sample_length / 3 + 4;
            if (sample_length && (length + tolerance < sample_length || length > sample_length + tolerance)) {
                continue;
            }
            unsigned score = score_sum(phrase, model.examples[i]) +
                             score_sum(model.examples[i], phrase);
            if (score <= support_limit) ++matches;
            if (score < closest) closest = score;
        }
        int64_t now = esp_timer_get_time();
        if (matches >= 2 && closest <= closest_limit && now - last_hit > 1200000) {
            last_hit = now;
            ++hits;
            ESP_LOGI("nova_wake", "Local wake phrase matched");
        }
    }
}

void nova_wake_feed(const int16_t *pcm, size_t count)
{
    int command = atomic_exchange(&enrollment_command, 0);
    if (command) {
        nova_wake_reset_capture();
        enrolled = 0;
        if (command == 2 && persist(false)) state = TRAINED;
    }
    if (!nova_wake_active() || !count) return;
    unsigned average = 0;
    for (size_t i = 0; i < count; ++i) average += abs(pcm[i]);
    average /= count;
    unsigned threshold = noise * 3 + 30;
    bool voice = average > threshold;
    if (waiting_for_quiet) {
        quiet_count = voice ? 0 : quiet_count + 1;
        if (quiet_count >= 8) nova_wake_reset_capture();
        return;
    }
    if (!frame_count && !voice) {
        noise = (noise * 15 + average) / 16;
        return;
    }
    if (voice) quiet_count = 0;
    else ++quiet_count;

    if (frame_count == FRAME_MAX) {
        frame_count = 0;
        waiting_for_quiet = true;
        return;
    }
    if (quiet_count >= 8) {
        unsigned length = frame_count - (quiet_count - 1);
        if (length >= FRAME_MIN) complete(length);
        nova_wake_reset_capture();
        return;
    }
    feature(pcm, count, frames[frame_count++]);
}
