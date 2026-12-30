/*
 * The emulator runtime: tasks, pacing, the presenter, pausing for the
 * setup screen, and the boot sequence (see emu.h).
 */
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/temperature_sensor.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "emu/ble_hid.h"
#include "emu/board.h"
#include "emu/disks.h"
#include "emu/lcd.h"
#include "emu/net.h"
#include "emu/sdcard.h"
#include "emu/speaker.h"
#include "emu/touch.h"
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
#include "touch_gt911_trial.h"
#include "hid_touch_route.h"
#include "hid_touch_acquisition.h"
#if !CONFIG_EMU_HID_COMBINED_STAGING || !CONFIG_EMU_HID_USB_ONLY_TRIAL || !CONFIG_EMU_BOARD_WAVESHARE || !CONFIG_EMU_HID_MANAGED || CONFIG_EMU_SETUP_SCREEN || CONFIG_EMU_WIFI || CONFIG_EMU_BLE_HID || CONFIG_BT_ENABLED || CONFIG_ESP_WIFI_ENABLED
#error "Guest touch bench requires managed Waveshare USB-only base, without setup/WiFi/BLE"
#endif
#endif
#include "emu_internal.h"
#include "emudbg.h"

#define VIEW_H          BOARD_LCD_V_RES
#define PRESENT_MS      40

/* Long-press here (top-right corner) for the setup screen: 100 pixels on
 * the 1024 x 600 MaTouch, as much of the screen elsewhere
 */
#define SETUP_ZONE_X    (BOARD_LCD_H_RES - BOARD_LCD_H_RES * 100 / 1024)
#define SETUP_ZONE_Y    (BOARD_LCD_V_RES * 100 / 600)
#define SETUP_HOLD_MS   2000
#define TOUCH_POLL_MS   20
#define TOUCHPAD_SLOP       (BOARD_LCD_V_RES / 90)

static const char *TAG = "emu";

static const emu_machine_t *M;
static uint16_t *s_strip0;              /* the presenter's first strip, kept from power-on */
static _Atomic bool s_reset_requested;
static volatile uint32_t s_frames;      /* written by the emulation task only */

/* Pausing the emulation (setup screen, disk changes) */
enum { PAUSE_RUN, PAUSE_REQUEST, PAUSE_ACK };
static _Atomic int s_pause_state;
#define s_pause_request (s_pause_state != PAUSE_RUN)
#define s_paused (s_pause_state == PAUSE_ACK)
static volatile bool s_present_on = true;
/* The presenter in a round (its rows made, its strips or rows put to the
 * panel) and the console's screen dump holding it off; both read and
 * written in sequential consistency: the presenter sets busy and then
 * looks at s_present_on and s_present_held, the others change those and
 * then look at busy, so one side always sees the other (present_quiet())
 */
static volatile bool s_present_busy;
static volatile int s_present_held;
static TaskHandle_t s_present_task;     /* woken after each frame (line keys) */
static _Atomic bool s_failed;
static _Atomic bool s_started;                  /* the emulation task runs */
static _Atomic bool s_supervising;     /* the supervisor reads the touch (the machine runs) */
static SemaphoreHandle_t s_pause_lock;
static _Atomic int s_present_ready;    /* 0 pending, 1 ready, -1 allocation failure */
#if CONFIG_EMU_SPEAKER
static _Atomic bool s_audio_active;           /* serialized by startup / pause lock */
#endif
#define START_TIMEOUT_MS 5000
#define PAUSE_TIMEOUT_MS 2000

static void startup_failed(const char *reason)
{
    emu_set_message(reason);
    s_failed = true;
    ESP_LOGE(TAG, "STARTUP_FAILED: %s; resources retained", reason);
}

/* Set before restarting the board for a big memory block: start the machine
 * right away afterwards instead of showing the setup screen
 */
#define START_AFTER_RESTART     0x454D5521u
static RTC_NOINIT_ATTR uint32_t s_start_after_restart;

static emu_info_t s_info = { .temperature = NAN };
static int64_t s_session_start;
static uint16_t *s_fb;
static char s_drive_info[96];
static char s_message[256];      /* the ROM messages run to ~180 characters */

const emu_machine_t *emu_machine(void)
{
    return M;
}

const char *emu_drive_info(void)
{
    return s_drive_info;
}

void emu_set_drive_info(const char *text)
{
    snprintf(s_drive_info, sizeof(s_drive_info), "%s", text);
}

const char *emu_message(void)
{
    return s_message;
}

void emu_set_message(const char *text)
{
    snprintf(s_message, sizeof(s_message), "%s", text ? text : "");
}

bool emu_started(void)
{
    return s_started;
}

bool emu_failed(void)
{
    return s_failed;
}

/* view_width is for 600 lines: as wide in proportion to this panel's height */
int emu_view_width(void)
{
    int w = (M->view_width * VIEW_H / 600 + 1) & ~1;
    return w > BOARD_LCD_H_RES ? BOARD_LCD_H_RES : w;
}

void emu_request_reset(void)
{
    atomic_store_explicit(
        &s_reset_requested,
        true,
        memory_order_release
    );
}

void emu_reboot_into_machine(void)
{
    s_start_after_restart = START_AFTER_RESTART;
    esp_restart();
}

#include "hid_runtime.h"
#include "hid_boot_identity.h"
#include "esp_random.h"

static emu_hid_boot_identity_t s_hid_boot_identity =
    EMU_HID_BOOT_IDENTITY_INITIALIZER;

#if CONFIG_EMU_HID_MANAGED
static bool virtual_hid_boot_provider(
    void *context, uint64_t *value)
{
    (void)context;
    esp_fill_random(value, sizeof(*value));
    return true;
}
#endif

uint64_t emu_virtual_hid_boot_id(void)
{
    return emu_hid_boot_identity_get(
        &s_hid_boot_identity);
}

#include "hid_requester.h"

#if CONFIG_EMU_HID_COMBINED_STAGING
#include "hid_bundle.h"
#if CONFIG_EMU_BLE_HID
#include "hid_ble_keyboard_bridge.h"
#include "hid_ble_mouse_bridge.h"
#endif
#if !CONFIG_EMU_HID_MANAGED
#error "Combined HID requires managed console mode"
#endif
static emu_hid_bundle_t s_combined_hid=EMU_HID_BUNDLE_INITIALIZER;
#define s_virtual_hid (s_combined_hid.runtime)
#else
static emu_hid_runtime_t s_virtual_hid;

static emu_hid_requester_t s_hid_requester =
    EMU_HID_REQUESTER_INITIALIZER;
#endif

static TaskHandle_t s_hid_owner;

static uint64_t virtual_hid_clock(void *context)
{
    (void)context;
    return (uint64_t)esp_timer_get_time();
}

static void virtual_hid_wait(void *context)
{
    (void)context;
    vTaskDelay(1);
}

emu_hid_call_result_t emu_virtual_hid_call(
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    uint64_t timeout_us
)
{
    /*
     * Task-context only. Never call from an ISR,
     * from the emulation owner, or while holding
     * a lock required by the emulation owner.
     */

#if CONFIG_EMU_HID_COMBINED_STAGING
    emu_hid_requester_t *requester=emu_hid_bundle_requester(&s_combined_hid);
    if (!requester) return EMU_HID_CALL_NOT_READY;
#else
    if (atomic_load_explicit(
        &s_hid_requester.ready,
        memory_order_acquire
    ) == 0u) {
        return EMU_HID_CALL_NOT_READY;
    }
#endif

    if (xTaskGetCurrentTaskHandle() == s_hid_owner) {
        return EMU_HID_CALL_INVALID;
    }

    return emu_hid_requester_call(
#if CONFIG_EMU_HID_COMBINED_STAGING
        requester,
#else
        &s_hid_requester,
#endif
        request,
        response,
        timeout_us
    );
}

static void virtual_hid_emit(
    void *context,
    uint8_t usage,
    bool pressed
)
{
    (void)context;

    if (M->hid_key != NULL) {
        M->hid_key(usage, pressed);
    }
}

#if CONFIG_EMU_HID_COMBINED_STAGING
/* START COMBINED HID STARTUP CANDIDATE */
static _Atomic bool s_combined_commit;
static bool s_combined_terminal; /* owner only */

/* Admission is limited to this explicitly opted-in bench configuration.
 * The callback check is necessary, not general platform qualification.
 * No physical guest touch, BLE or WiFi may be enabled in the trial. */
static bool combined_hid_platform_qualified(void)
{
#if CONFIG_EMU_HID_USB_ONLY_TRIAL && CONFIG_EMU_BOARD_WAVESHARE && CONFIG_EMU_HID_MANAGED && CONFIG_USJ_ENABLE_USB_SERIAL_JTAG && !CONFIG_EMU_BLE_HID && !CONFIG_EMU_WIFI && !CONFIG_BT_ENABLED && !CONFIG_ESP_WIFI_ENABLED
    return M != NULL && M->hid_key != NULL && M->hid_mouse != NULL;
#else
    return false;
#endif
}

static emu_mouse_emit_result_t virtual_hid_mouse_emit(void *context,int dx,int dy,uint8_t buttons)
{
    (void)context;
    if (!M->hid_mouse) return EMU_MOUSE_EMIT_UNCERTAIN;
    M->hid_mouse(dx,dy,buttons);
    return EMU_MOUSE_EMIT_RETURNED; /* callback returned, not guest ACK */
}

/* START COMBINED BLE PRODUCER WIRING */
#if CONFIG_EMU_BLE_HID
static emu_ble_keyboard_bridge_t s_combined_ble_keyboard;
static emu_ble_mouse_bridge_t s_combined_ble_mouse;
#endif
static bool combined_hid_prepare_producers(void *context,emu_hid_physical_t *keys,emu_mouse_ingress_t *mouse)
{
    (void)context;
#if CONFIG_EMU_BLE_HID
    return emu_ble_keyboard_bridge_init(&s_combined_ble_keyboard,keys) &&
           emu_ble_mouse_bridge_init(&s_combined_ble_mouse,mouse,CONFIG_EMU_MOUSE_DIVIDER);
#else
    (void)keys;(void)mouse;
    return true;
#endif
}
static bool combined_hid_start_physical(void)
{
    /* Main task only, after owner publication and before guest admission. */
    if (s_failed || !emu_hid_bundle_requester(&s_combined_hid)) return false;
#if CONFIG_EMU_BLE_HID
    const ble_hid_callbacks_t cb={
        .key=NULL,.mouse=NULL,
        .keyboard_source=emu_ble_keyboard_bridge_callbacks(&s_combined_ble_keyboard),
        .mouse_source=emu_ble_mouse_bridge_callbacks(&s_combined_ble_mouse)
    };
    return ble_hid_start(&cb); /* copies callback vector; no fallback */
#else
    return true;
#endif
}
/* END COMBINED BLE PRODUCER WIRING */

static bool combined_hid_owner_prepare(bool qualified)
{
    const emu_hid_bundle_config_t cfg={
        .boot_id=emu_virtual_hid_boot_id(), .qualified=qualified,
        .key_emit=M->hid_key?virtual_hid_emit:NULL,
        .mouse_emit=M->hid_mouse?virtual_hid_mouse_emit:NULL,
        .clock=virtual_hid_clock,.wait=virtual_hid_wait,
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
        .touch_slop=M->touchpad?TOUCHPAD_SLOP:0,
#else
        .touch_slop=0, /* No physical touch producer outside this bench. */
#endif
        .prepare_producers=combined_hid_prepare_producers,
    };
    return emu_hid_bundle_prepare(&s_combined_hid,&cfg);
}

static bool combined_hid_owner_publish_after_commit(void)
{
    /* Owner waits, main task decides after its remaining startup work. */
    while (!s_failed && !atomic_load_explicit(&s_combined_commit,memory_order_acquire))
        vTaskDelay(1);
    if (s_failed) {
        (void)emu_hid_bundle_abort_prepared(&s_combined_hid);
        return false;
    }
    if (!emu_hid_bundle_publish(&s_combined_hid)) return false;
    /* A timeout may race publication after commit. Storage remains retained,
     * but no physical admission or guest start on that failing boot. */
    if (s_failed) {
        emu_hid_runtime_shutdown(&s_combined_hid.runtime);
        s_combined_terminal=true;
        return false;
    }
    return true;
}

static bool combined_hid_wait_state(emu_hid_bundle_state_t target)
{
    const int64_t deadline=esp_timer_get_time()+START_TIMEOUT_MS*1000LL;
    while (!s_failed) {
        emu_hid_bundle_state_t state=emu_hid_bundle_state(&s_combined_hid);
        if (state==target) return true;
        if (state==EMU_HID_BUNDLE_FAILED || esp_timer_get_time()>=deadline) break;
        vTaskDelay(1);
    }
    return false;
}

static bool combined_hid_commit_startup(void)
{
    if (!combined_hid_wait_state(EMU_HID_BUNDLE_PREPARED)) return false;
    atomic_store_explicit(&s_combined_commit,true,memory_order_release);
    return combined_hid_wait_state(EMU_HID_BUNDLE_PUBLISHED);
}

static void combined_hid_owner_observe_failure(void)
{
    /* Called only on owner, after successful publication. Never free or
     * republish storage. Service closed mailbox to allow caller recovery. */
    if (s_failed && !s_combined_terminal) {
        emu_hid_runtime_shutdown(&s_combined_hid.runtime);
        s_combined_terminal=true;
    }
}
/* END COMBINED HID STARTUP CANDIDATE */
/* START COMBINED CONSOLE DISPATCH */
/* Serialized console task only. The acquire getter is evaluated for
 * every line: console startup can precede bundle publication. */
bool emu_virtual_hid_dispatch_combined(const char *line, size_t length,
                                      emu_hid_reply_t *reply)
{
    if (!reply) return false;
    *reply=(emu_hid_reply_t){0};
    emu_hid_requester_t *requester=emu_hid_bundle_requester(&s_combined_hid);
    /* Owner identity is immutable after publication. Never wait on self. */
    if (requester && xTaskGetCurrentTaskHandle()==s_hid_owner) return false;
    const emu_hid_combined_dispatch_t dispatch={
        .managed=true,
        .boot_id=emu_virtual_hid_boot_id(),
        .mouse_qualified=combined_hid_platform_qualified(),
        .requester=requester
    };
    return emu_hid_dispatch_combined(&dispatch,line,length,reply);
}
/* END COMBINED CONSOLE DISPATCH */
#endif

static void virtual_hid_enter(void)
{
#if CONFIG_EMU_HID_COMBINED_STAGING
    combined_hid_owner_observe_failure();
    if (s_combined_terminal) return;
#endif
    if (M->hid_key != NULL) {
        emu_hid_runtime_enter(&s_virtual_hid);
    }
}

static void virtual_hid_service(void)
{
#if CONFIG_EMU_HID_COMBINED_STAGING
    combined_hid_owner_observe_failure();
#endif
    emu_hid_runtime_service(
        &s_virtual_hid,
        (uint64_t)esp_timer_get_time()
    );
}

/* ---- The emulation task (core 1) ---- */

static void emulation_task(void *arg)
{
#if CONFIG_EMU_HID_COMBINED_STAGING
    s_hid_owner=xTaskGetCurrentTaskHandle();
    if (!combined_hid_owner_prepare(combined_hid_platform_qualified())) {
        s_failed=true;
        ESP_LOGE(TAG, "combined HID preparation failed; resources retained");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!combined_hid_owner_publish_after_commit()) {
        /* Main may already have reported a startup failure. */
        s_failed=true;
        if (emu_hid_bundle_state(&s_combined_hid)==EMU_HID_BUNDLE_PUBLISHED) {
            for (;;) {
                virtual_hid_service();
                vTaskDelay(1);
            }
        }
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
#else
    emu_hid_runtime_init(
        &s_virtual_hid,
        virtual_hid_emit,
        NULL
    );

    s_hid_owner = xTaskGetCurrentTaskHandle();

    emu_hid_requester_publish(
        &s_hid_requester,
        &s_virtual_hid.adapter,
        virtual_hid_clock,
        virtual_hid_wait,
        NULL
    );
#endif

    while (!s_started) {
        virtual_hid_service();
        vTaskDelay(1);
    }
    int64_t next = esp_timer_get_time();

    for (;;) {
        if (s_pause_request) {
            emu_hid_runtime_leave(&s_virtual_hid);

            do {
                virtual_hid_service();

                int expected = PAUSE_REQUEST;
                atomic_compare_exchange_strong(&s_pause_state, &expected, PAUSE_ACK);
                if (s_pause_request) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            } while (s_pause_request);
            next = esp_timer_get_time();
        }
        if (!s_started) {
            emu_hid_runtime_leave(&s_virtual_hid);
            virtual_hid_service();
            vTaskDelay(1);
            continue;
        }

        if (atomic_exchange_explicit(
            &s_reset_requested,
            false,
            memory_order_acq_rel
        )) {
            emu_hid_runtime_leave(&s_virtual_hid);

            M->reset();
            emudbg_rearm();
        }

        virtual_hid_enter();
        virtual_hid_service();

        M->run_frame();
        s_frames++;
        emudbg_frame_end();
        if (M->line_key != NULL && s_present_task != NULL) {
            xTaskNotifyGive(s_present_task);    /* a frame to look at */
        }

#if CONFIG_EMU_SPEAKER
        /* The speaker's I2S clock sets the pace: stay ~2 frames ahead of it */
        if (M->audio_pending != NULL && s_audio_active) {
            while (M->audio_pending() > M->audio_hz / 25 &&
                   !s_pause_request &&
                   !atomic_load_explicit(
                       &s_reset_requested,
                       memory_order_acquire
                   )) {
                virtual_hid_service();
                vTaskDelay(1);
            }
            continue;
        }
#endif
        emu_screen_t mode = { 0 };
        M->screen_mode(&mode);
        next += 1000000 / (mode.hz > 0 ? mode.hz : 60);
        int64_t now = esp_timer_get_time();
        if (next > now) {
            vTaskDelay(pdMS_TO_TICKS((next - now) / 1000));
        } else if (now - next > 100000) {
            next = now;     /* too far behind: don't try to catch up */
        }
    }
}

/* Stop the emulation task between frames (and the presenter) */
/* Until the presenter has finished the round it may be in. A round goes
 * on after s_present_on falls, and the setup screen's task (priority 6 on
 * core 0) preempted the presenter's (5, core 0) in the middle of one: once
 * the screen was drawn and LVGL waited, the presenter put its round's
 * remaining strips over it, the machine's picture from that strip down
 * left on the setup screen until something there was drawn again
 * (2026-12-17, esp32ami on the Tab5: rows 208-688 of Workbench's window).
 * At most half a second (a round takes ~30 ms; a stuck one shouldn't hang
 * the pause)
 */
static bool present_quiet(void)
{
    const int64_t deadline = esp_timer_get_time() + 500000;
    while (__atomic_load_n(&s_present_busy, __ATOMIC_SEQ_CST)) {
        if (esp_timer_get_time() >= deadline) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

static void resume(void);

static bool pause(void)
{
    __atomic_store_n(&s_present_on, false, __ATOMIC_SEQ_CST);
    s_pause_state = PAUSE_REQUEST;
    emudbg_suspend();
    const int64_t deadline = esp_timer_get_time() + PAUSE_TIMEOUT_MS * 1000LL;
    while (!s_paused) {
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGE(TAG, "pause: no emulation ACK");
            resume();
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!present_quiet()) {
        ESP_LOGE(TAG, "pause: no presenter ACK");
        resume();
        return false;
    }
    return true;
}

/* The console's screen dump: no presenter round while it renders the
 * machine's lines itself (a machine's render_line() isn't made for two
 * tasks at once: esp32ami's keeps the last line it drew for the next
 * call). Afterwards the presenter draws everything again
 */
bool emu_present_hold(bool hold)
{
    if (hold) {
        __atomic_add_fetch(&s_present_held, 1, __ATOMIC_SEQ_CST);
        if (!present_quiet()) {
            __atomic_sub_fetch(&s_present_held, 1, __ATOMIC_SEQ_CST);
            return false;
        }
    } else {
        __atomic_sub_fetch(&s_present_held, 1, __ATOMIC_SEQ_CST);
    }
    return true;
}

static void resume(void)
{
    __atomic_store_n(&s_present_on, true, __ATOMIC_SEQ_CST);
    s_pause_state = PAUSE_RUN;
    emudbg_resume();
}

bool emu_paused(void (*fn)(void *arg), void *arg)
{
    /* The setup screen holds the lock while it's open */
    if (!s_started || s_pause_lock == NULL || fn == NULL ||
        xSemaphoreTake(s_pause_lock, pdMS_TO_TICKS(PAUSE_TIMEOUT_MS)) != pdTRUE) {
        return false;
    }
    if (!s_started || !pause()) {
        xSemaphoreGive(s_pause_lock);
        return false;
    }
    fn(arg);
    if (s_started) {
        resume();
    }
    xSemaphoreGive(s_pause_lock);
    return true;
}

static void start_fn(void *arg)
{
    bool *ok = arg;
    *ok = M->start();
    if (*ok) {
        s_session_start = esp_timer_get_time();
    }
}

/* Called with CPU, presenter, supervisor and stats excluded. A failed
 * start may have invalidated the old machine. Never resume it. */
static void restart_machine(void *arg)
{
    bool *ok = arg;
    *ok = false;
#if CONFIG_EMU_SPEAKER
    if (s_audio_active) {
        if (!speaker_stop()) {
            s_started = false;
            startup_failed("restart: audio stop not acknowledged");
            return;
        }
        s_audio_active = false;
    }
#endif
    start_fn(ok);
    if (!*ok) {
        s_started = false;
        s_failed = true;
        ESP_LOGE(TAG, "restart: machine initialization failed; %s; resources retained", s_message);
        return;
    }
#if CONFIG_EMU_SPEAKER
    if (M->audio_render) {
        if (!speaker_start(M->audio_hz, M->audio_render)) {
            s_started = false;
            *ok = false;
            startup_failed("restart: audio start failed");
            return;
        }
        s_audio_active = true;
    }
#endif
}

bool emu_restart(void)
{
    bool ok = false;
    return emu_paused(restart_machine, &ok) && ok;
}

typedef struct {
    int drive;
    bool taken;
} offer_t;

/* Same fail-closed restart as the console; never retry a partial start. */
static void offer_fn(void *arg)
{
    offer_t *o = arg;
    if (disks_offer(o->drive) == NULL) {
        return;
    }
    disks_config()->take_offer(o->drive);
    o->taken = true;
    if (!s_started) {
        return;
    }
    ESP_LOGI(TAG, "restarting the %s as its disk asks", M->short_name);
    bool ok = false;
    restart_machine(&ok);
    if (!ok) {
        o->taken = false;
        /* No second initialization of a potentially invalid machine. */
        ESP_LOGE(TAG, "disk offer restart failed");
    }
}

bool emu_take_offer(int drive)
{
    offer_t o = { drive, false };
    return emu_paused(offer_fn, &o) && o.taken;
}

void emu_info(emu_info_t *info)
{
    *info = s_info;
    info->state = !s_started ? EMU_SETUP : s_paused ? EMU_PAUSED : EMU_RUNNING;
    if (info->state == EMU_RUNNING && M->halted && M->halted()) {
        info->state = EMU_HALTED;
    }
    if (info->state == EMU_RUNNING && emudbg_stopped()) {
        info->state = EMU_STOPPED;
    }
    info->session_s = s_started ? (esp_timer_get_time() - s_session_start) / 1000000 : 0;
}

/* ---- Chip temperature, on request ----
 *
 * Reading the sensor blocks interrupts on the reading core for a moment,
 * which on core 0 made the LCD's bounce buffer refill late (picture
 * artefacts). So it's read on core 1, above the emulation's priority, with
 * the sensor powered only while it's read.
 */
#define TEMPERATURE_EVERY_US    5000000

static TaskHandle_t s_temperature_task;

static void temperature_task(void *arg)
{
    temperature_sensor_handle_t tsens = NULL;
    temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&tcfg, &tsens) != ESP_OK) {
        ESP_LOGW(TAG, "temperature sensor unavailable");
        for (;;) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        float celsius;
        if (temperature_sensor_enable(tsens) == ESP_OK) {
            if (temperature_sensor_get_celsius(tsens, &celsius) == ESP_OK) {
                s_info.temperature = celsius;
            }
            temperature_sensor_disable(tsens);
        }
    }
}

void emu_measure_temperature(void)
{
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (s_temperature_task != NULL && (last == 0 || now - last >= TEMPERATURE_EVERY_US)) {
        last = now;
        xTaskNotifyGive(s_temperature_task);
    }
}

/* ---- Every second (core 0): speed, core loads, the machine's chores ---- */

static void stats_task(void *arg)
{
    uint32_t last_frames = s_frames;
    int64_t last = esp_timer_get_time();
    uint32_t last_idle[2] = { ulTaskGetIdleRunTimeCounterForCore(0),
                              ulTaskGetIdleRunTimeCounterForCore(1) };
    uint32_t last_resyncs = 0;
    for (int tick = 1;; tick++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        /* Do not inspect/persist machine state during restart. */
        bool inspect = s_started && xSemaphoreTake(s_pause_lock, 0) == pdTRUE;
        if (inspect && s_started) {
            disks_poll();
            if (M->every_second) {
                M->every_second();
            }
        }

        uint32_t resyncs = lcd_resyncs();
        if (resyncs != last_resyncs) {
            ESP_LOGW(TAG, "LCD output was out of step, put right at VSYNC (%lu times since start)",
                     (unsigned long)resyncs);
            last_resyncs = resyncs;
        }

        uint32_t frames = s_frames;
        int64_t now = esp_timer_get_time();
        float elapsed = now - last;
        for (int core = 0; core < 2; core++) {
            uint32_t idle = ulTaskGetIdleRunTimeCounterForCore(core);
            float busy = 100.0f - (idle - last_idle[core]) * 100.0f / elapsed;
            s_info.load[core] = busy < 0 ? 0 : busy > 100 ? 100 : busy;
            last_idle[core] = idle;
        }

        if (inspect && s_started && !s_paused) {
            emu_screen_t mode = { 0 };
            M->screen_mode(&mode);
            s_info.fps = (frames - last_frames) * 1e6f / elapsed;
            s_info.speed = (int)(s_info.fps * 100 / mode.hz + 0.5f);
            if (tick % 5 == 0) {
                char line[160] = "";
                if (M->console_info) {
                    M->console_info(line, sizeof(line));
                }
                ESP_LOGI(TAG, "%.1f fps (%d%% of %d Hz) %s", s_info.fps, s_info.speed, mode.hz, line);
            }
        } else {
            s_info.fps = 0;
            s_info.speed = 0;
        }
        if (inspect) {
            xSemaphoreGive(s_pause_lock);
        }
        last_frames = frames;
        last = now;
#if CONFIG_EMU_WIFI && CONFIG_EMUDBG
        /* A debugger's requests don't wait for the radio to wake */
        net_low_latency(emudbg_connected());
#endif
    }
}

/* ---- Presenter (core 0): the machine's screen onto the panel ---- */

static inline uint32_t expand565(uint16_t c)
{
    return (c | ((uint32_t)c << 16)) & 0x07E0F81F;
}

/* The presenter's drawing in internal RAM on the S3: from flash/PSRAM its
 * code took the shared instruction cache from the emulation on core 1
 */
#if CONFIG_IDF_TARGET_ESP32S3
#define PRESENT_HOT IRAM_ATTR
#else
#define PRESENT_HOT
#endif

static inline uint16_t blend565(uint16_t a, uint16_t b, int w)
{
    if (a == b || w == 0) {
        return a;
    }
    uint32_t c = (expand565(a) * (32 - w) + expand565(b) * w) >> 5;
    c &= 0x07E0F81F;
    return (uint16_t)(c | (c >> 16));
}

/* The vertical weight is uniform across a row. Keep this loop separate
 * so its simpler arithmetic does not change the general blend loop.
 * Clearing each channel's low bit before shifting prevents channel mixing.
 */
static PRESENT_HOT __attribute__((noinline)) void blend_half_row(const uint16_t *a,
                                                                const uint16_t *b,
                                                                uint16_t *dst, int n)
{
    for (int x = 0; x < n; x++) {
        uint16_t p = a[x], q = b[x];
        dst[x] = (p & q) + (((p ^ q) & 0xF7DE) >> 1);
    }
}

typedef struct {
    uint16_t pos;               /* source pixel */
    uint8_t w;                  /* weight of the next one, 0..32 */
} tap_t;

/* Source position of each destination pixel, sampled at pixel centres */
static void make_taps(tap_t *taps, int dst, int src, bool smooth)
{
    for (int i = 0; i < dst; i++) {
        if (!smooth) {
            taps[i].pos = i * src / dst;
            taps[i].w = 0;
            continue;
        }
        int32_t p = ((2 * i + 1) * src * 32) / (2 * dst) - 16;    /* 1/32 pixel */
        if (p < 0) {
            p = 0;
        }
        int pos = p >> 5;
        int w = p & 31;
        if (pos >= src - 1) {
            pos = src - 1;
            w = 0;
        }
        taps[i].pos = pos;
        taps[i].w = w;
    }
}

static PRESENT_HOT void scale_row(const uint16_t *src, uint16_t *dst, const tap_t *taps, int n)
{
    for (int x = 0; x < n; x++) {
        const tap_t t = taps[x];
        dst[x] = t.w ? blend565(src[t.pos], src[t.pos + 1], t.w) : src[t.pos];
    }
}

/* Exact 3:2 pixel-centre taps: 26/16/5 in the interior, clamped at
 * both ends. The selector guarantees an even source width of at least two.
 * The first tap carries the cropped source origin.
 */
static PRESENT_HOT __attribute__((noinline)) void scale_row_3_2(const uint16_t *src,
                                                              uint16_t *dst,
                                                              const tap_t *taps, int n)
{
    int sw = (n / 3) * 2;
    src += taps[0].pos;
    uint16_t p = src[0], q = src[1];
    dst[0] = p;
    dst[1] = (p & q) + (((p ^ q) & 0xF7DE) >> 1);
    for (int i = 2; i < sw; i += 2) {
        p = src[i];
        uint16_t next = src[i + 1];
        dst[2] = blend565(q, p, 5);
        dst[3] = blend565(q, p, 26);
        dst[4] = (p & next) + (((p ^ next) & 0xF7DE) >> 1);
        q = next;
        dst += 3;
    }
    dst[2] = q;
}

static bool use_3_2_scaler(int src, int dst, bool smooth)
{
    return smooth && src >= 2 && dst * 2 == src * 3;
}

static PRESENT_HOT uint32_t line_hash(const uint16_t *line, int width)
{
    const uint32_t *p = (const uint32_t *)line;
    uint32_t h = 2166136261u;
    for (int i = 0; i < width / 2; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

/* Only rows whose source lines changed are scaled and written: every write
 * to the PSRAM framebuffer competes with the LCD's own reads of it, and too
 * many make the refill late (artefacts, a picture shifted by some lines)
 */
#define MAX_SOURCE_LINES    1024

/* With the machine's line keys, every 2 s the lines are rendered and
 * compared all the same: a change a key missed shows within that
 */
#define AUDIT_MS            2000

/* With line keys the presenter looks after each emulated frame (the
 * emulation task wakes it; every PRESENT_MS at the longest) instead of every
 * PRESENT_MS: a pointer's move shows within the frame. What it draws is held
 * to PRESENT_ROWS_PER_S panel rows a second: a round over its share makes
 * the next ones wait, so a scroll that changes every row leaves the PSRAM's
 * time to the emulation. 30 whole pictures on the Tab5 (its rows go by
 * strips): every second frame at 50 or 60 Hz, evenly (50 gave ~35 a second
 * at 50 Hz, unevenly, core 0 76% busy instead of 54%); on the MaTouch, whose
 * framebuffer the panel's refills read, the 25 the presenter could draw
 * every 40 ms before.
 */
#ifndef PRESENT_ROWS_PER_S
#define PRESENT_ROWS_PER_S  (VIEW_H * (LCD_STRIPS ? 30 : 25))
#endif

/* The presenter's second strip (Tab5) only with this much internal DMA
 * RAM left after it. Internal RAM that runs out sends allocations to the
 * P4's low-power SRAM (0x50108000, the heap's last internal choice), many
 * times slower: the second strip taken at the presenter's start put
 * esp32ami's 8 KB emulation stack there, and the A1200 ran at 0-20%.
 * Taken once the machine runs, its own needs met first.
 */
#define STRIP_RESERVE       (48 * 1024)

/* Widest source line (the Amiga's super-hires frames on the Tab5), widest
 * picture on the panel (the whole width on the Tab5; on the MaTouch the
 * machine's own, internal RAM is short there)
 */
#if BOARD_LCD_H_RES >= 1280
#define MAX_SOURCE_WIDTH    1536
#define MAX_VIEW_W(own)     BOARD_LCD_H_RES
#else
#define MAX_SOURCE_WIDTH    1024
#define MAX_VIEW_W(own)     (own)
#endif

/* Where the picture is on the panel now (the presenter's; touches follow it) */
static volatile int s_view_x, s_view_y, s_view_w, s_view_h, s_src_x, s_src_w;

/* The picture's rows, made from the source lines: two scaled lines kept
 * while the next rows use them (moving down, the second becomes the first)
 */
typedef struct {
    uint16_t *src, *rows[2];
    int have[2];                /* the source lines in rows[] (-1: none) */
    const tap_t *xtaps, *ytaps;
    uint32_t *hashes;
    int width, vw;              /* a source line's pixels, a row's */
    bool scale_3_2;
} rows_t;

static PRESENT_HOT bool row_changed(const uint8_t *changed, const tap_t *t)
{
    return changed[t->pos] || (t->w && changed[t->pos + 1]);
}

/* Picture row r: the scaled line, or the two blended into out */
static PRESENT_HOT const uint16_t *make_row(rows_t *m, int r, uint16_t *out)
{
    int y = m->ytaps[r].pos, w = m->ytaps[r].w;
    int need[2] = { y, w ? y + 1 : -1 };
    for (int k = 0; k < 2; k++) {
        if (need[k] < 0 || m->have[k] == need[k]) {
            continue;
        }
        if (k == 0 && m->have[1] == need[0]) {
            uint16_t *t = m->rows[0];
            m->rows[0] = m->rows[1];
            m->rows[1] = t;
            m->have[0] = m->have[1];
            m->have[1] = -1;
            continue;
        }
        M->render_line(need[k], m->src);
        /* Cache the snapshot actually scaled: the machine may change a row
         * after the change-detection pass. */
        m->hashes[need[k]] = line_hash(m->src, m->width);
        if (m->scale_3_2) {
            scale_row_3_2(m->src, m->rows[k], m->xtaps, m->vw);
        } else {
            scale_row(m->src, m->rows[k], m->xtaps, m->vw);
        }
        m->have[k] = need[k];
    }
    if (!w) {
        return m->rows[0];
    }
    if (w == 16) {
        blend_half_row(m->rows[0], m->rows[1], out, m->vw);
    } else {
        for (int x = 0; x < m->vw; x++) {
            out[x] = blend565(m->rows[0][x], m->rows[1][x], w);
        }
    }
    return out;
}

static PRESENT_HOT void present_task(void *arg)
{
    uint16_t *fb = arg;
    const int default_w = emu_view_width();
    const int max_w = MAX_VIEW_W(default_w);
    const bool smooth = M->scale == EMU_SCALE_SMOOTH;
    rows_t rm = {
        .src = heap_caps_malloc(MAX_SOURCE_WIDTH * sizeof(uint16_t), MALLOC_CAP_INTERNAL),
        .rows = {
            heap_caps_malloc(max_w * sizeof(uint16_t), MALLOC_CAP_INTERNAL),
            heap_caps_malloc(max_w * sizeof(uint16_t), MALLOC_CAP_INTERNAL),
        },
    };
    uint16_t *out = heap_caps_malloc(max_w * sizeof(uint16_t), MALLOC_CAP_INTERNAL);
    tap_t *xtaps = heap_caps_malloc(max_w * sizeof(tap_t), MALLOC_CAP_INTERNAL);
    static tap_t ytaps[VIEW_H];
    uint32_t *hashes = heap_caps_calloc(MAX_SOURCE_LINES, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    uint8_t *changed = heap_caps_malloc(MAX_SOURCE_LINES, MALLOC_CAP_SPIRAM);
    uint32_t *keys = M->line_key ? heap_caps_calloc(MAX_SOURCE_LINES, sizeof(uint32_t), MALLOC_CAP_SPIRAM)
                                 : NULL;
    if (!rm.src || !rm.rows[0] || !rm.rows[1] || !out ||
        !xtaps || !hashes || !changed || (M->line_key && !keys)) {
        free(rm.src);
        free(rm.rows[0]);
        free(rm.rows[1]);
        free(out);
        free(xtaps);
        free(hashes);
        free(changed);
        free(keys);
        s_present_ready = -1;
        /* The task handle stays valid until a board reset. */
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    /* Tab5: rows go to the panel through a strip in internal RAM (else into
     * the framebuffer: the MaTouch's own, or the copy lcd_flush() turns);
     * a second one, the PPA turning one while the next is made, once the
     * machine runs and only with STRIP_RESERVE left (see there)
     */
    uint16_t *strips[LCD_STRIP_BUFFERS] = { NULL };
    if (LCD_STRIPS) {
        strips[0] = s_strip0 ? s_strip0
                             : heap_caps_aligned_calloc(64, LCD_STRIP_ROWS * BOARD_LCD_H_RES, sizeof(uint16_t),
                                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        s_strip0 = NULL;
    }
    const bool have_strips = strips[0] != NULL;
    if (LCD_STRIPS && !have_strips) {
        /* Drawing through the framebuffer in PSRAM instead: its traffic
         * starves a machine that reads PSRAM all the time (esp32sgi at 3%
         * instead of 70%, 2026-12-05): say so
         */
        ESP_LOGW(TAG, "presenter: no strip in internal DMA RAM (%u KB free, %u KB wanted): drawing through "
                 "PSRAM, the machine slower", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024),
                 (unsigned)(LCD_STRIP_ROWS * BOARD_LCD_H_RES * sizeof(uint16_t) / 1024));
    }
    int n_strips = have_strips, next_strip = 0;
    bool second_tried = !have_strips || LCD_STRIP_BUFFERS < 2;
    rm.xtaps = xtaps;
    rm.ytaps = ytaps;
    rm.hashes = hashes;
    int64_t audit_at = esp_timer_get_time() + AUDIT_MS * 1000LL;
    int64_t ready_at = 0;                   /* the rows' budget: no round before */
    uint32_t last_signature = 0;
    emu_screen_t last = { 0 };
    int vx = 0, vy = 0, vw = 0, vh = 0;     /* the picture on the panel */
    int sx = 0, sw = 0;                     /* the strips' columns: whole LCD_STRIP_COLS */
    bool redraw = true, clear = false;
    s_present_ready = 1;
    while (!s_started) {
        vTaskDelay(1);
    }

    for (;;) {
        __atomic_store_n(&s_present_busy, false, __ATOMIC_SEQ_CST);     /* (out of a round: see present_quiet()) */
        if (keys != NULL) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PRESENT_MS));
        } else {
            vTaskDelay(pdMS_TO_TICKS(PRESENT_MS));
        }
        __atomic_store_n(&s_present_busy, true, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&s_present_on, __ATOMIC_SEQ_CST) || __atomic_load_n(&s_present_held, __ATOMIC_SEQ_CST)) {
            last_signature = 0;     /* redraw everything afterwards */
            redraw = true;
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (now < ready_at) {
            continue;
        }
        uint32_t signature = M->screen_signature();
        bool audit = keys != NULL && now >= audit_at;
        if (signature == last_signature && !audit) {
            continue;
        }
        last_signature = signature;
        if (audit) {
            audit_at = now + AUDIT_MS * 1000LL;
        }

        emu_screen_t mode = { 0 };
        M->screen_mode(&mode);
        if (mode.width <= 0 || mode.height <= 0 ||
            mode.width > MAX_SOURCE_WIDTH || mode.height > MAX_SOURCE_LINES) {
            continue;
        }
        if (mode.src_w <= 0 || mode.src_x < 0 || mode.src_x + mode.src_w > mode.width) {
            mode.src_x = 0;
            mode.src_w = mode.width;
        }
        mode.view_w = mode.view_w > 0 && mode.view_w <= max_w ? mode.view_w : default_w;
        mode.view_h = mode.view_h > 0 && mode.view_h <= VIEW_H ? mode.view_h : VIEW_H;
        if (mode.width != last.width || mode.height != last.height || mode.view_w != last.view_w ||
            mode.view_h != last.view_h || mode.src_x != last.src_x || mode.src_w != last.src_w) {
            clear |= mode.view_w != last.view_w || mode.view_h != last.view_h;
            vw = mode.view_w;
            vh = mode.view_h;
            vx = (BOARD_LCD_H_RES - vw) / 2;
            vy = (VIEW_H - vh) / 2;
            rm.scale_3_2 = use_3_2_scaler(mode.src_w, vw, smooth);
            make_taps(xtaps, vw, mode.src_w, smooth);
            for (int x = 0; x < vw; x++) {
                xtaps[x].pos += mode.src_x;
            }
            make_taps(ytaps, vh, mode.height, smooth);
            sx = vx & ~(LCD_STRIP_COLS - 1);
            sw = (vx + vw + LCD_STRIP_COLS - 1) & ~(LCD_STRIP_COLS - 1);
            sw = (sw > BOARD_LCD_H_RES ? BOARD_LCD_H_RES : sw) - sx;
            if (have_strips) {
                /* (the columns beside the picture stay black) */
                lcd_strips_wait(0);
                for (int i = 0; i < n_strips; i++) {
                    memset(strips[i], 0, LCD_STRIP_ROWS * BOARD_LCD_H_RES * sizeof(uint16_t));
                }
            }
            s_view_x = vx;
            s_view_y = vy;
            s_view_w = vw;
            s_view_h = vh;
            s_src_x = mode.src_x;
            s_src_w = mode.src_w;
            last = mode;
            redraw = true;
        }
        rm.width = mode.width;
        rm.vw = vw;
        if (clear && have_strips) {
            /* All black first: the copy holds none of the picture */
            memset(fb, 0, VIEW_H * BOARD_LCD_H_RES * sizeof(uint16_t));
            lcd_flush(0, VIEW_H);
            clear = false;
        } else if (clear) {
            /* Black around the picture: above, below, left and right */
            memset(fb, 0, vy * BOARD_LCD_H_RES * sizeof(uint16_t));
            memset(fb + (vy + vh) * BOARD_LCD_H_RES, 0,
                   (VIEW_H - vy - vh) * BOARD_LCD_H_RES * sizeof(uint16_t));
            for (int r = vy; r < vy + vh; r++) {
                memset(fb + r * BOARD_LCD_H_RES, 0, vx * sizeof(uint16_t));
                memset(fb + r * BOARD_LCD_H_RES + vx + vw, 0,
                       (BOARD_LCD_H_RES - vx - vw) * sizeof(uint16_t));
            }
        }

        /* Which source lines changed since the last time: their keys (each
         * read before the line is rendered, so a change after it shows next
         * time), or their pixels' hashes
         */
        for (int y = 0; y < mode.height; y++) {
            bool c = redraw;
            if (keys != NULL) {
                uint32_t k = M->line_key(y);
                c |= k != keys[y];
                keys[y] = k;
            }
            if (keys == NULL || audit) {
                M->render_line(y, rm.src);
                c |= line_hash(rm.src, mode.width) != hashes[y];
            }
            changed[y] = c;
        }
        redraw = false;

        if (!second_tried && s_started) {
            second_tried = true;
            size_t bytes = LCD_STRIP_ROWS * BOARD_LCD_H_RES * sizeof(uint16_t);
            size_t left = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
            if (n_strips < LCD_STRIP_BUFFERS && left >= bytes + STRIP_RESERVE) {
                uint16_t *s = heap_caps_aligned_calloc(64, bytes, 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
                if (s != NULL) {
                    strips[n_strips++] = s;
                }
            }
            ESP_LOGI(TAG, "presenter: %d strips (internal DMA RAM free: %u KB)", n_strips,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024));
        }

        rm.have[0] = rm.have[1] = -1;
        int drawn = 0;                      /* panel rows */
        if (have_strips) {
            /* Strips of rows with a changed one: every row made again (a
             * strip's memory is a later one's), rows beside the picture
             * black; each made while the PPA turns the one before
             */
            for (int y0 = 0; y0 < VIEW_H; y0 += LCD_STRIP_ROWS) {
                int n = VIEW_H - y0 < LCD_STRIP_ROWS ? VIEW_H - y0 : LCD_STRIP_ROWS;
                int r0 = y0 - vy < 0 ? 0 : y0 - vy;
                int r1 = y0 + n - vy > vh ? vh : y0 + n - vy;
                bool any = false;
                for (int r = r0; r < r1 && !any; r++) {
                    any = row_changed(changed, &ytaps[r]);
                }
                if (!any) {
                    continue;
                }
                uint16_t *strip = strips[next_strip];
                next_strip = (next_strip + 1) % n_strips;
                lcd_strips_wait(n_strips - 1);      /* (this one's last turn done) */
                for (int k = 0; k < n; k++) {
                    uint16_t *d = strip + k * sw;
                    int r = y0 + k - vy;
                    if (r < 0 || r >= vh) {
                        memset(d, 0, sw * sizeof(uint16_t));
                        continue;
                    }
                    d += vx - sx;
                    const uint16_t *line = make_row(&rm, r, d);
                    if (line != d) {
                        memcpy(d, line, vw * sizeof(uint16_t));
                    }
                }
                lcd_put_strip(strip, sx, sw, y0, n);
                drawn += n;
            }
        } else {
            int first = VIEW_H, last_row = -1;  /* rows written */
            for (int r = 0; r < vh; r++) {
                if (!row_changed(changed, &ytaps[r])) {
                    continue;
                }
                const uint16_t *line = make_row(&rm, r, out);
                memcpy(fb + (vy + r) * BOARD_LCD_H_RES + vx, line, vw * sizeof(uint16_t));
                first = vy + r < first ? vy + r : first;
                last_row = vy + r;
                drawn++;
            }
            if (clear) {
                first = 0;
                last_row = VIEW_H - 1;
                clear = false;
            }
            lcd_flush(first, last_row + 1);
        }
        if (keys != NULL && drawn > 0) {
            ready_at = (ready_at > now ? ready_at : now) + drawn * 1000000LL / PRESENT_ROWS_PER_S;
        }
    }
}

/* ---- Setup screen and touch (core 0) ---- */

#define SUPERVISOR_PRIO 6

#if CONFIG_EMU_SETUP_SCREEN

/* The setup screen while the machine runs is shown by the main task (the
 * one that showed it at boot: emu_run() keeps it), not by the supervisor
 * that sees the corner held: the supervisor's stack is in PSRAM, and what
 * the screen does — a choice's set() saving to NVS, the volume saved as it
 * closes, start() on a Restart mapping a ROM's flash — turns the caches
 * off, which asserts on a PSRAM stack and rebooted the board (esp32oric's
 * Model row on the Tab5, 2026-11-19). The main task's 16 KB are internal.
 */
static SemaphoreHandle_t s_setup_go, s_setup_done;

/* Pause the machine, show the setup screen, restart it if a choice changed */
static void setup_while_running(void)
{
    xSemaphoreTake(s_pause_lock, portMAX_DELAY);
    if (!s_started || !pause()) {
        xSemaphoreGive(s_pause_lock);
        return;
    }
    emu_ui_result_t r;
    emu_ui_run(s_fb, true, &r);
    if (r.changed) {
        ESP_LOGI(TAG, "restarting the %s with the new settings", M->short_name);
        bool ok = false;
        restart_machine(&ok);
    } else if (r.reset) {
        M->reset();
    }
    if (s_started) {
        resume();
    }
    xSemaphoreGive(s_pause_lock);
}

/* From the supervisor: the main task shows the setup screen; back when it
 * closes (the supervisor mustn't read the touch meanwhile)
 */
static void show_setup(void)
{
    if (s_setup_go == NULL) {
        setup_while_running();          /* (no main task waiting: never so) */
        return;
    }
    xSemaphoreGive(s_setup_go);
    xSemaphoreTake(s_setup_done, portMAX_DELAY);
}

/* The main task, once the machine runs: the setup screen when asked */
static void setup_loop(void)
{
    vTaskPrioritySet(NULL, SUPERVISOR_PRIO);    /* as when the supervisor showed it */
    for (;;) {
        xSemaphoreTake(s_setup_go, portMAX_DELAY);
        setup_while_running();
        ESP_LOGI(TAG, "setup screen closed: %u bytes of the main task's stack never used",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
        xSemaphoreGive(s_setup_done);
    }
}

#endif

/* The picture where the presenter last put it: on the panel, and the
 * machine's columns shown there
 */
typedef struct {
    int x, y, w, h;
    int src_x, src_w;
    int width, height;          /* the machine's picture */
} view_t;

static void picture_view(view_t *v)
{
    emu_screen_t mode = { 0 };
    M->screen_mode(&mode);
    *v = (view_t){ s_view_x, s_view_y, s_view_w, s_view_h, s_src_x, s_src_w, mode.width, mode.height };
    if (v->w <= 0 || v->h <= 0 || v->src_w <= 0) {
        v->w = emu_view_width();
        v->x = (BOARD_LCD_H_RES - v->w) / 2;
        v->y = 0;
        v->h = VIEW_H;
        v->src_x = 0;
        v->src_w = mode.width;
    }
}

/* The touch screen as a touchpad (machines with .touchpad), anywhere on
 * the panel: a finger moving more than TOUCHPAD_SLOP pixels moves the
 * pointer as far as it goes on the picture, a tap clicks the left button
 * (held TOUCHPAD_CLICK_MS), touching again within TOUCHPAD_AGAIN_MS of a
 * tap drags with it, holding still for TOUCHPAD_RIGHT_MS holds the right
 * one down until the finger lifts (menus). From esp32ami's.
 */
#if CONFIG_EMU_HID_COMBINED_STAGING
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
static bool s_combined_touch_available; /* main writes before s_supervising */
static emu_touch_acq_t s_touch_acq=EMU_TOUCH_ACQ_INITIALIZER;
static TaskHandle_t s_touch_acq_task;
static void touch_acquisition_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Only the worker may block on the bus. Notification is a wakeup,
         * not a request payload or a publication fence for the sample. */
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        if(emu_touch_acq_worker_claim(&s_touch_acq)){
            touch_sample_t sample=touch_gt911_trial_poll();
            (void)emu_touch_acq_worker_complete(&s_touch_acq,sample);
        }
    }
}
#endif
#else
#define TOUCHPAD_CLICK_MS   60
#define TOUCHPAD_AGAIN_MS   300
#define TOUCHPAD_RIGHT_MS   500

static void touchpad(int x, int y, bool pressed, const view_t *v)
{
    static enum { IDLE, PENDING, MOVE, DRAG, RIGHT } state;
    static int x0, y0, lx, ly, fx, fy;
    static uint8_t held;            /* the buttons the machine has down */
    static bool again;
    static int64_t t0, t_tap;
    int64_t now = esp_timer_get_time();
    if (!pressed) {
        if (state == PENDING) {
            M->touchpad(0, 0, 1);
            vTaskDelay(pdMS_TO_TICKS(TOUCHPAD_CLICK_MS));
            M->touchpad(0, 0, 0);
            t_tap = esp_timer_get_time();
        } else if (held) {
            M->touchpad(0, 0, 0);
        }
        held = 0;
        state = IDLE;
        return;
    }
    if (state == IDLE) {
        x0 = lx = x;
        y0 = ly = y;
        fx = fy = 0;
        t0 = now;
        again = now - t_tap < TOUCHPAD_AGAIN_MS * 1000LL;
        state = PENDING;
        return;
    }
    if (state == PENDING) {
        if (abs(x - x0) <= TOUCHPAD_SLOP && abs(y - y0) <= TOUCHPAD_SLOP) {
            if (now - t0 >= TOUCHPAD_RIGHT_MS * 1000LL) {
                state = RIGHT;
                held = 2;
                M->touchpad(0, 0, held);
            }
            return;
        }
        state = again ? DRAG : MOVE;
    }
    /* The finger's move in the machine's pixels, the fractions kept */
    fx += (x - lx) * v->src_w;
    fy += (y - ly) * v->height;
    lx = x;
    ly = y;
    int dx = fx / v->w, dy = fy / v->h;
    fx -= dx * v->w;
    fy -= dy * v->h;
    uint8_t buttons = state == DRAG ? 1 : state == RIGHT ? 2 : 0;
    if (dx || dy || buttons != held) {
        held = buttons;
        M->touchpad(dx, dy, buttons);
    }
}

#endif

/* Touches: a long press in the top-right corner opens the setup screen;
 * on the picture (anywhere for a touchpad) they go to the machine if it
 * wants them
 */
static void supervisor_task(void *arg)
{
#if CONFIG_EMU_HID_COMBINED_STAGING
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
    emu_touch_route_t route=EMU_TOUCH_ROUTE_INITIALIZER;
    while (!s_supervising) vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    emu_touchpad_bridge_t *bridge=emu_hid_bundle_touchpad(&s_combined_hid);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
        bool locked=s_combined_touch_available&&s_touch_acq_task&&bridge&&
            s_started&&!s_failed&&xSemaphoreTake(s_pause_lock,0)==pdTRUE;
        emu_mouse_ingress_token_t current;
        bool eligible=locked&&s_started&&!s_failed&&!s_pause_request&&
            emu_touchpad_bridge_capture(bridge,&current);
        uint64_t now=(uint64_t)esp_timer_get_time();
        emu_touch_acq_reply_t completed={0};
        emu_touch_acq_result_t ar=emu_touch_acq_poll(&s_touch_acq,
            eligible?&current:NULL,now,TOUCH_GT911_TRIAL_READ_BUDGET_US,&completed);
        /* Pending or idle worker: tick timers, never synthesize UP/DOWN.
         * Expired work stays retired until its original completion is drained. */
        touch_sample_t sample={.kind=TOUCH_SAMPLE_NO_DATA};
        const emu_mouse_ingress_token_t *ticket=eligible?&current:NULL;
        if(ar==EMU_TOUCH_ACQ_SAMPLE){
            sample=completed.sample;ticket=&completed.ticket;
        }else if(ar==EMU_TOUCH_ACQ_LOST){
            sample.kind=TOUCH_SAMPLE_FAULT;ticket=NULL;
        }
        emu_touchpad_view_t mapped={0};
        if(eligible&&sample.kind==TOUCH_SAMPLE_DOWN){
            view_t v;picture_view(&v);
            mapped=(emu_touchpad_view_t){v.w,v.h,v.src_w,v.height};
        }
        now=(uint64_t)esp_timer_get_time();
        if(ar==EMU_TOUCH_ACQ_SAMPLE&&
           (now<completed.requested_us||now-completed.requested_us>=TOUCH_GT911_TRIAL_READ_BUDGET_US))
            sample.kind=TOUCH_SAMPLE_FAULT;
        eligible=eligible&&ticket&&s_started&&!s_failed&&!s_pause_request&&
            ticket->epoch==emu_hid_physical_epoch(&s_combined_hid.runtime.physical);
        (void)emu_touch_route_poll(&route,bridge,ticket,now,eligible,sample.kind,
            sample.track_id,false,sample.x,sample.y,
            sample.kind==TOUCH_SAMPLE_DOWN?&mapped:NULL,
            EMU_TOUCH_FRESHNESS_TRIAL_US,SETUP_HOLD_MS*UINT64_C(1000));
        /* Capture a NEW token only for a NEW acquisition, never for a reply.
         * If the slot is still outstanding, request refuses it. */
        if(locked&&s_started&&!s_failed&&!s_pause_request&&
           emu_touchpad_bridge_capture(bridge,&current)&&
           emu_touch_acq_request(&s_touch_acq,current,(uint64_t)esp_timer_get_time())){
            xTaskNotifyGive(s_touch_acq_task);
        }
        if(locked)xSemaphoreGive(s_pause_lock);
    }
#else
    /* USB bench: neither the legacy reader nor the strict reader admits
     * contacts to the guest. Keep the existing supervisor task lifecycle. */
    while (!s_supervising) vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    for (;;) vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
#endif
#else
    int64_t held_since = 0;
    bool forwarding = false;
    int last_x = 0, last_y = 0;

    while (!s_supervising) {            /* (the setup screen reads the touch meanwhile) */
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
        int x = 0, y = 0;
        bool pressed = false;
        touch_read(&x, &y, &pressed);
#if CONFIG_EMU_SETUP_SCREEN
        bool in_zone = x >= SETUP_ZONE_X && y <= SETUP_ZONE_Y;
#else
        bool in_zone = false;
#endif

        if (!s_started || xSemaphoreTake(s_pause_lock, 0) != pdTRUE) {
            continue;
        }
        if (!s_started) {
            xSemaphoreGive(s_pause_lock);
            continue;
        }
        if (M->touchpad != NULL && !s_paused) {
            if (pressed && (forwarding || !in_zone)) {
                view_t v;
                picture_view(&v);
                touchpad(x, y, true, &v);
                forwarding = true;
            } else if (!pressed && forwarding) {
                touchpad(x, y, false, NULL);
                forwarding = false;
            }
        } else if (M->touch != NULL && !s_paused) {
            view_t v;
            picture_view(&v);
            if (pressed && (forwarding || (!in_zone && x >= v.x && x < v.x + v.w))) {
                int mx = v.src_x + (x - v.x) * v.src_w / v.w;
                int my = (y - v.y) * v.height / v.h;
                last_x = mx < 0 ? 0 : mx >= v.width ? v.width - 1 : mx;
                last_y = my < 0 ? 0 : my >= v.height ? v.height - 1 : my;
                M->touch(last_x, last_y, true);
                forwarding = true;
            } else if (!pressed && forwarding) {
                M->touch(last_x, last_y, false);
                forwarding = false;
            }
        }

        xSemaphoreGive(s_pause_lock);
#if CONFIG_EMU_SETUP_SCREEN
        if (!pressed || !in_zone || forwarding) {
            held_since = 0;
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (held_since == 0) {
            held_since = now;
        } else if (now - held_since >= SETUP_HOLD_MS * 1000LL) {
            held_since = 0;
            /* Wait for the finger to lift so the setup screen doesn't see it */
            do {
                vTaskDelay(pdMS_TO_TICKS(50));
                touch_read(&x, &y, &pressed);
            } while (pressed);
            show_setup();
        }
#endif
    }
#endif
}

/* ---- Boot ---- */

const char *emu_reset_reason(void)
{
    static const char *const names[] = {
        [ESP_RST_UNKNOWN] = "unknown",
        [ESP_RST_POWERON] = "power-on",
        [ESP_RST_EXT] = "external reset",
        [ESP_RST_SW] = "software restart",
        [ESP_RST_PANIC] = "panic",
        [ESP_RST_INT_WDT] = "interrupt watchdog",
        [ESP_RST_TASK_WDT] = "task watchdog",
        [ESP_RST_WDT] = "watchdog",
        [ESP_RST_DEEPSLEEP] = "deep sleep",
        [ESP_RST_BROWNOUT] = "brownout",
        [ESP_RST_SDIO] = "SDIO",
        [ESP_RST_USB] = "USB",
        [ESP_RST_JTAG] = "JTAG",
        [ESP_RST_EFUSE] = "eFuse",
        [ESP_RST_PWR_GLITCH] = "power glitch",
        [ESP_RST_CPU_LOCKUP] = "CPU lockup",
    };
    unsigned reason = esp_reset_reason();
    const char *name = reason < sizeof(names) / sizeof(names[0]) ? names[reason] : NULL;
    return name ? name : "unknown";
}

static void log_reset_reason(void)
{
    ESP_LOGI(TAG, "reset reason: %s (%u)", emu_reset_reason(), (unsigned)esp_reset_reason());
}

#if CONFIG_EMU_HID_COMBINED_STAGING
/* No direct keyboard or relative mouse callbacks from NimBLE. */
#else
static void hid_key(uint8_t usage, bool pressed)
{
    if (M->hid_key) {
        M->hid_key(usage, pressed);
    }
}

static void hid_mouse(int dx, int dy, uint8_t buttons)
{
    if (M->hid_mouse) {
        M->hid_mouse(dx, dy, buttons);
    }
}
#endif

/* A task with its stack in internal RAM, else in PSRAM: a machine that took
 * most of the internal RAM (esp32sgi's CPU caches, 2026-12-05: 3 KB left at
 * Start) had no emulation task, unnoticed: "running", no frames, and the
 * setup corner waiting for a frame for ever. On the P4 "internal" is the
 * main SRAM alone: the heap's LP SRAM (0x50108000, 32 KB) is internal too
 * but slow from the main cores, and with the main SRAM short a plain
 * xTaskCreatePinnedToCore() put the emulation task's stack there without a
 * word (esp32ami at 40% from 2026-12-05 to 12-17: the web server's transfer
 * stacks had taken the room). Only the main SRAM is DMA-capable there.
 */
static bool make_task(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                      TaskHandle_t *handle, BaseType_t core)
{
#if CONFIG_IDF_TARGET_ESP32P4
    if (xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, handle, core,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT) == pdPASS) {
        return true;
    }
    ESP_LOGW(TAG, "%s task: main SRAM short (%u free, largest block %u): its stack in PSRAM", name,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
#else
    if (xTaskCreatePinnedToCore(fn, name, stack, arg, prio, handle, core) == pdPASS) {
        return true;
    }
    ESP_LOGW(TAG, "%s task: internal RAM short (%u free, largest block %u): its stack in PSRAM", name,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#endif
    if (xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, handle, core,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        return true;
    }
    ESP_LOGE(TAG, "no %s task: PSRAM %u free, largest block %u", name,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    return false;
}

void emu_run(const emu_machine_t *machine)
{
    M = machine;

#if CONFIG_EMU_HID_COMBINED_STAGING
    if (!combined_hid_platform_qualified()) {
        startup_failed("combined HID platform not qualified");
        return;
    }
#endif

#if CONFIG_EMU_HID_MANAGED
    if (!emu_hid_boot_identity_init(
            &s_hid_boot_identity,
            virtual_hid_boot_provider,
            NULL)) {
        ESP_LOGW(TAG,
                 "Virtual HID boot identity unavailable");
    }
#endif

    /* Set local time rules before initializing the machine,
     * storage and optional network services.
     */
    setenv("TZ", CONFIG_EMU_TIMEZONE, 1);
    tzset();

    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s; NVS preserved", esp_err_to_name(err));
        startup_failed("NVS initialization");
        return;
    }
    s_pause_lock = xSemaphoreCreateMutex();
    if (s_pause_lock == NULL) {
        startup_failed("pause mutex allocation");
        return;
    }
#if CONFIG_EMU_SPEAKER
    speaker_load(CONFIG_EMU_SPEAKER_VOLUME);
#endif

#if CONFIG_EMU_SETUP_SCREEN
    bool start_now = s_start_after_restart == START_AFTER_RESTART;
#endif
    s_start_after_restart = 0;
    /* The presenter's first strip before the machine takes internal RAM:
     * its DMA-capable part is what the strip needs, and a machine keeping
     * its hot state there "if it fits" (esp32sgi's 128 KB of CPU caches)
     * left 4 KB of it by Start: no strip, the presenter drawing through
     * PSRAM, and its traffic slowing the machine to 3% (2026-12-05)
     */
    if (LCD_STRIPS) {
        s_strip0 = heap_caps_aligned_calloc(64, LCD_STRIP_ROWS * BOARD_LCD_H_RES, sizeof(uint16_t),
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    if (M->reserve_memory) {
        M->reserve_memory();
    }

    bool sd = sdcard_mount();
    s_info.sd_card = sd;

    if (!sd && sdcard_mount_state() != SDCARD_STATE_UNAVAILABLE) {
        s_failed = true;
        ESP_LOGE(TAG, "SD lifecycle uncertain; runtime startup stopped");

        /*
         * Do not start storage, disks, network, or machine consumers.
         * Do not automatically restart over uncertain SD resources.
         */
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    if (M->storage) {
        M->storage(sd);
    }
    if (s_drive_info[0] == 0) {
        emu_set_drive_info(sd ? "Disk images on the SD card" : "No SD card: no disk images");
    }
    if (sd && M->disks) {
        if (disks_init(M->disks)) {
            disks_restore();
        } else {
            ESP_LOGW(TAG, "Disk folder unavailable; no disk restoration");
            emu_set_drive_info("Disk folder unavailable");
        }
    }

    s_fb = lcd_init();
    if (s_fb != NULL) {
        memset(s_fb, 0, BOARD_LCD_H_RES * BOARD_LCD_V_RES * sizeof(uint16_t));
        lcd_flush(0, BOARD_LCD_V_RES);
    }
    emu_console_start_result_t console_result =
        emu_console_start(s_fb);

    switch (console_result) {
    case EMU_CONSOLE_START_OK:
        break;

    case EMU_CONSOLE_START_DRIVER_ERROR:
        startup_failed("console driver initialization");
        return;

    case EMU_CONSOLE_START_TASK_ERROR:
        startup_failed("console task initialization");
        return;

    case EMU_CONSOLE_START_CLEANUP_ERROR:
        startup_failed("console cleanup incomplete");
        return;

    default:
        startup_failed("unknown console initialization result");
        return;
    }
    log_reset_reason();
    if (s_fb == NULL) {
        startup_failed("LCD initialization");
        return;
    }
#if CONFIG_EMU_HID_COMBINED_STAGING
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
    s_combined_touch_available=touch_init()&&touch_gt911_trial_prepare();
    ESP_LOGW(TAG, "USB_TOUCH_HID_TRIAL: strict physical touch=%d; BLE disabled",
             (int)s_combined_touch_available);
#else
    bool setup_touch_available=touch_init();
    ESP_LOGW(TAG, "USB_ONLY_HID_TRIAL: guest touch and BLE disabled; setup touch=%d",
             (int)setup_touch_available);
#endif
#else
    if (!touch_init()) {
        ESP_LOGW(TAG, "GT911 unavailable; serial input only");
    }
#endif

#if CONFIG_EMU_WIFI
    bool net = net_init();     /* before BLE: WiFi needs the larger internal RAM blocks */
#if CONFIG_EMU_WEB
    if (net) {
        emu_web_start();
    }
#endif
#if CONFIG_EMUDBG
    if (net) {
        emudbg_serve(CONFIG_EMUDBG_PORT);
    }
#endif
#endif
#if CONFIG_EMU_HID_COMBINED_STAGING
    /* Managed BLE starts only after the bundle has been published. */
#else
#if CONFIG_EMU_BLE_HID
    if (err == ESP_OK) {
        static const ble_hid_callbacks_t callbacks = { .key = hid_key, .mouse = hid_mouse };
        ble_hid_start(&callbacks);
    }
#endif
#endif
    if (xTaskCreatePinnedToCoreWithCaps(stats_task, "stats", 4096, NULL, 2, NULL, 0,
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT) != pdPASS) {
        startup_failed("stats task (PRAM/disk persistence)");
        return;
    }
    if (xTaskCreatePinnedToCore(temperature_task, "temperature", 2560, NULL, 11,
                                &s_temperature_task, 1) != pdPASS) {
        s_temperature_task = NULL;
        ESP_LOGW(TAG, "temperature task unavailable");
    }

#if CONFIG_EMU_SPEAKER
    if (M->audio_enable) {
        M->audio_enable(true);
    }
#endif
    /* Above the presenter (5): a blinking cursor keeps presenting, and at
     * priority 4 the long-press corner never got 2 s of polls (even idle).
     * Stack in PSRAM (like emudbg): on the CBM the largest internal block at
     * start is often under 10 KB — without this the supervisor never ran
     * ("no supervisor task"), so the corner died. Made before the machine
     * starts, then idle until it runs: made after, a machine that took the
     * PSRAM left it none (the MaTouch's ST with a Pasti disk in, 2026-12-01:
     * no touchpad, no corner). It only polls the touch: the setup screen
     * (LVGL's ~16 KB, flash writes) is the main task's.
     */
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
    if(s_combined_touch_available &&
       xTaskCreatePinnedToCoreWithCaps(touch_acquisition_task,"touch-acquire",
           6144,NULL,SUPERVISOR_PRIO-1,&s_touch_acq_task,0,
           MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)!=pdPASS){
        s_combined_touch_available=false;
        ESP_LOGW(TAG,"strict touch acquisition task unavailable; USB HID only");
    }
#endif
    bool supervisor = s_fb != NULL &&
        xTaskCreatePinnedToCoreWithCaps(supervisor_task, "supervisor", 16384, NULL, SUPERVISOR_PRIO,
                                        NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    if (!supervisor) {
        startup_failed("touch supervisor task");
        return;
    }

    /* The setup screen first; again whenever the machine can't start */
#if CONFIG_EMU_SETUP_SCREEN
    for (bool first = true;; first = false) {
#else
    for (;;) {
#endif
#if CONFIG_EMU_SETUP_SCREEN
        if (s_fb != NULL && (!start_now || !first)) {
            emu_ui_result_t r;
            emu_ui_run(s_fb, false, &r);
        }
#endif
        if (M->start()) {
            emu_set_message(NULL);
            break;
        }
        if (s_message[0] == 0) {
            emu_set_message("The machine couldn't start: see the log.");
        }
#if !CONFIG_EMU_SETUP_SCREEN
        s_failed = true;
        ESP_LOGE(TAG, "STARTUP_FAILED: %s", s_message);
        return;
#endif
        if (s_fb == NULL) {
            return;
        }
    }
    s_session_start = esp_timer_get_time();

    if (!make_task(present_task, "present", 4096, s_fb, 5, &s_present_task, 0)) {
        startup_failed("presenter task");
        return;
    }
    const int64_t deadline = esp_timer_get_time() + START_TIMEOUT_MS * 1000LL;
    while (s_present_ready == 0 && esp_timer_get_time() < deadline) {
        vTaskDelay(1);
    }
    if (s_present_ready != 1) {
        startup_failed("presenter allocation or readiness timeout");
        return;
    }
    if (!make_task(emulation_task, "emulation", 8192, NULL, 10, NULL, 1)) {
        startup_failed("emulation task");
        return;
    }
#if CONFIG_EMU_SETUP_SCREEN
    s_setup_go = xSemaphoreCreateBinary();
    s_setup_done = xSemaphoreCreateBinary();
    if (!s_setup_go || !s_setup_done) {
        startup_failed("setup synchronization");
        return;
    }
#endif
#if CONFIG_EMU_SPEAKER
    if (M->audio_render) {
        if (!speaker_start(M->audio_hz, M->audio_render)) {
            startup_failed("audio start failed");
            return;
        }
        s_audio_active = true;
    }
#endif
#if CONFIG_EMU_HID_COMBINED_STAGING
    if (!combined_hid_commit_startup()) {
        startup_failed("combined HID publication timeout or failure");
        return;
    }
    if (!combined_hid_start_physical()) {
        startup_failed("combined HID physical startup failed");
        return;
    }
#endif
    /* Both tasks are behind the startup gate until this publication. */
    s_started = true;
    s_supervising = true;
    ESP_LOGI(TAG, "RUNTIME_STARTED");

    ESP_LOGI(TAG, "Free internal: %u bytes, PSRAM: %u bytes",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#if CONFIG_EMU_SETUP_SCREEN
    if (supervisor) {
        setup_loop();                   /* never returns */
    }
#endif
}
