/*
 * Waveshare ESP32-P4: ES8311 + power amplifier through BSP 2.0.1.
 * Keep the machine's stereo frame contract and the I2S clock as master.
 * The physical speaker is mono; send the same averaged sample in both
 * slots, at the requested frame rate (no resampling).
 */
#include <stdatomic.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "emu/speaker.h"
#include "bsp/esp32_p4_platform.h"
#include "esp_codec_dev.h"

#define CHUNK_FRAMES    256
#define STACK           4096
#define STOP_TIMEOUT_MS 2000
#define NVS_NAMESPACE   "speaker"
#define MUTE_BIT        0x100u
#define VOLUME_MASK     0xffu

static const char *TAG = "speaker";
static speaker_render_t s_render;
static int s_rate;
static esp_codec_dev_handle_t s_codec;
static atomic_uint s_controls = 100;
static int s_saved_volume = -1, s_saved_muted = -1;
static atomic_uint_least32_t s_missing;
static atomic_bool s_fault;

typedef enum {
    AUDIO_COLD, AUDIO_STARTING, AUDIO_RUNNING, AUDIO_STOPPING,
    AUDIO_IDLE, AUDIO_FAILED
} audio_state_t;
static _Atomic audio_state_t s_state = AUDIO_COLD;

static int clamp_percent(int value)
{
    return value < 0 ? 0 : value > 100 ? 100 : value;
}

static int32_t gain_for(unsigned controls)
{
    int32_t volume = controls & VOLUME_MASK;
    return (controls & MUTE_BIT) ? 0 : volume * volume * 65536 / 10000;
}

/* The descriptor and BSP-owned I2S/I2C remain allocated for the boot.
 * No speculative deletion of BSP interfaces or shared bus teardown.
 */
static bool output_close(void)
{
    int err = esp_codec_dev_close(s_codec);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "codec close failed: %d; resources retained", err);
        return false;
    }
    return true;
}

static bool output_start(int rate)
{
    if (s_codec == NULL) {
        /* Audio init creates the data interface; speaker_init only
         * initializes I2C itself if that interface does not yet exist.
         */
        esp_err_t err = bsp_i2c_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BSP I2C init failed: %s", esp_err_to_name(err));
            return false;
        }
        err = bsp_audio_init(NULL);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BSP audio init failed: %s", esp_err_to_name(err));
            return false;
        }
        s_codec = bsp_audio_codec_speaker_init();
        if (s_codec == NULL) {
            ESP_LOGE(TAG, "no ES8311 codec");
            return false;
        }
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = rate,
    };
    int err = esp_codec_dev_open(s_codec, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES8311 open failed: %d; resources retained", err);
        return false;
    }
    err = esp_codec_dev_set_out_vol(s_codec, 100);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES8311 volume init failed: %d", err);
        output_close();
        return false;
    }
    return true;
}

/* Validate the reported count, hold the last sample on a short render,
 * mix L/R using a wide accumulator, and apply software volume once.
 */
static void render_chunk(int16_t *buf)
{
    int n = s_render(buf, CHUNK_FRAMES);
    if (n < 0) n = 0;
    if (n > CHUNK_FRAMES) n = CHUNK_FRAMES;
    if (n < CHUNK_FRAMES) {
        atomic_fetch_add_explicit(&s_missing, CHUNK_FRAMES - n,
                                  memory_order_relaxed);
    }
    int32_t gain = gain_for(atomic_load(&s_controls));
    int16_t last = 0;
    for (int i = 0; i < CHUNK_FRAMES; ++i) {
        if (i < n) {
            int32_t mono = ((int32_t)buf[2*i] + buf[2*i+1]) / 2;
            last = (int16_t)((mono * gain) >> 16);
        }
        buf[2*i] = buf[2*i+1] = last;
    }
}

static void speaker_task(void *arg)
{
    (void)arg;
    static int16_t buf[CHUNK_FRAMES * 2];

    /* Creation can schedule us before speaker_start returns. */
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    bool codec_open = true;
    uint64_t fallback_fraction = 0;

    while (atomic_load(&s_state) == AUDIO_RUNNING) {
        render_chunk(buf);
        if (codec_open) {
            int err = esp_codec_dev_write(s_codec, buf, sizeof(buf));
            if (err == ESP_CODEC_DEV_OK) continue;

            ESP_LOGE(TAG, "ES8311 write failed: %d; switching to silent drain", err);
            atomic_store(&s_fault, true);
            output_close(); /* one attempt; never write again on uncertain state */
            codec_open = false;
        }

        /* The machine can pace itself against the sound ring. On a
         * returned write error, keep draining it without a busy loop.
         * Tick-based fallback is approximate, not an I2S clock.
         */
        fallback_fraction += (uint64_t)CHUNK_FRAMES * configTICK_RATE_HZ;
        TickType_t ticks = (TickType_t)(fallback_fraction / (unsigned)s_rate);
        fallback_fraction %= (unsigned)s_rate;
        vTaskDelay(ticks ? ticks : 1);
    }

    if (codec_open && !output_close()) {
        atomic_store(&s_fault, true);
    }
    /* ACK: no more render, codec or shared-buffer accesses by this task.
     * FreeRTOS reclaims the task after self-deletion.
     */
    atomic_store(&s_state, atomic_load(&s_fault) ? AUDIO_FAILED : AUDIO_IDLE);
    vTaskDelete(NULL);
}

uint32_t speaker_missing_frames(void)
{
    return atomic_load_explicit(&s_missing, memory_order_relaxed);
}

void speaker_load(int default_percent)
{
    /* Slider squared is the requested share of full scale. */
    int v = 0;
    int percent = clamp_percent(default_percent);
    while ((v + 1) * (v + 1) <= percent * 100) ++v;
    unsigned controls = (unsigned)v;
    s_saved_volume = s_saved_muted = -1;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t u;
        if (nvs_get_u8(h, "volume", &u) == ESP_OK && u <= 100) {
            controls = u;
            s_saved_volume = u;
        }
        if (nvs_get_u8(h, "muted", &u) == ESP_OK) {
            if (u) controls |= MUTE_BIT;
            s_saved_muted = u != 0;
        }
        nvs_close(h);
    }
    atomic_store(&s_controls, controls);
}

int speaker_volume(void)
{
    return atomic_load(&s_controls) & VOLUME_MASK;
}

bool speaker_muted(void)
{
    return (atomic_load(&s_controls) & MUTE_BIT) != 0;
}

void speaker_set_volume(int volume)
{
    unsigned v = (unsigned)clamp_percent(volume);
    unsigned old = atomic_load(&s_controls);
    while (!atomic_compare_exchange_weak(&s_controls, &old,
                                         (old & MUTE_BIT) | v)) {}
}

void speaker_set_muted(bool muted)
{
    if (muted) atomic_fetch_or(&s_controls, MUTE_BIT);
    else atomic_fetch_and(&s_controls, ~MUTE_BIT);
}

void speaker_save(void)
{
    unsigned controls = atomic_load(&s_controls);
    int volume = controls & VOLUME_MASK;
    int muted = (controls & MUTE_BIT) != 0;
    if (volume == s_saved_volume && muted == s_saved_muted) return;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        esp_err_t err = nvs_set_u8(h, "volume", (uint8_t)volume);
        if (err == ESP_OK) err = nvs_set_u8(h, "muted", (uint8_t)muted);
        if (err == ESP_OK) err = nvs_commit(h);
        if (err == ESP_OK) {
            s_saved_volume = volume;
            s_saved_muted = muted;
        } else {
            ESP_LOGW(TAG, "speaker settings save failed: %s", esp_err_to_name(err));
        }
        nvs_close(h);
    }
}

bool speaker_start(int rate, speaker_render_t render)
{
    if (rate <= 0 || render == NULL) return false;

    audio_state_t state = atomic_load(&s_state);
    if (state == AUDIO_RUNNING) {
        return rate == s_rate && render == s_render && !atomic_load(&s_fault);
    }
    if (state != AUDIO_COLD && state != AUDIO_IDLE) return false;
    if (!atomic_compare_exchange_strong(&s_state, &state, AUDIO_STARTING)) {
        return false;
    }

    if (!output_start(rate)) {
        atomic_store(&s_state, AUDIO_FAILED);
        return false;
    }

    s_render = render;
    s_rate = rate;
    atomic_store(&s_fault, false);
    TaskHandle_t task = NULL;
    if (xTaskCreatePinnedToCore(speaker_task, "speaker", STACK, NULL, 8,
                                &task, 0) != pdPASS) {
        ESP_LOGE(TAG, "speaker task creation failed");
        output_close();
        atomic_store(&s_state, AUDIO_FAILED);
        return false;
    }
    atomic_store(&s_state, AUDIO_RUNNING);
    xTaskNotifyGive(task);
    ESP_LOGI(TAG, "ES8311 speaker on, %d Hz, 16-bit dual mono", rate);
    return true;
}

bool speaker_stop(void)
{
    audio_state_t state = atomic_load(&s_state);
    if (state == AUDIO_COLD || state == AUDIO_IDLE) return true;
    if (state == AUDIO_RUNNING) {
        if (!atomic_compare_exchange_strong(&s_state, &state, AUDIO_STOPPING)) {
            return false;
        }
    } else if (state != AUDIO_STOPPING) {
        return false;
    }

    TickType_t start = xTaskGetTickCount();
    do {
        state = atomic_load(&s_state);
        if (state == AUDIO_IDLE) return true;
        if (state == AUDIO_FAILED) return false;
        vTaskDelay(1);
    } while ((TickType_t)(xTaskGetTickCount() - start) < pdMS_TO_TICKS(STOP_TIMEOUT_MS));

    /* Do not delete the task, free resources or restart over a live worker. */
    ESP_LOGE(TAG, "speaker stop timed out; worker/resources retained");
    return false;
}
