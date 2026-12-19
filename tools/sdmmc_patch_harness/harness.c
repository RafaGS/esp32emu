#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

/* Minimal simulated SDMMC environment. */

typedef int esp_err_t;

#define ESP_OK                   0
#define ESP_FAIL                -1
#define ESP_ERR_NO_MEM           0x101
#define ESP_ERR_INVALID_ARG      0x102
#define ESP_ERR_INVALID_STATE    0x103
#define ESP_ERR_INVALID_SIZE     0x104
#define ESP_ERR_TIMEOUT          0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_INVALID_CRC      0x109

#define SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE 1
#define CONFIG_PM_ENABLE 1

#define ESP_CACHE_MSYNC_FLAG_DIR_C2M 1
#define ESP_CACHE_MSYNC_FLAG_DIR_M2C 2

#define portMAX_DELAY UINT32_MAX
#define portTICK_PERIOD_MS 1

#define SCF_CMD_ADTC 0x0010
#define SCF_RSP_R1   0x0700
#define SCF_WAIT_BUSY 0x2000

#define MMC_APP_CMD 55
#define SD_SWITCH_VOLTAGE 11
#define MMC_WRITE_BLOCK_SINGLE 24
#define MMC_WRITE_BLOCK_MULTIPLE 25
#define SD_OCR_SDHC_CAP (1u << 30)

#define SDMMC_WRITE_CMD_TIMEOUT_MS 5000
#define SDMMC_DEFAULT_CMD_TIMEOUT_MS 1000
#define SD_SPI_R2_CARD_LOCKED 1

#define MMC_R1_CURRENT_STATE(r) (((r)[0] >> 9) & 15)

#define ESP_LOGE(...) ((void)0)
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGV(...) ((void)0)

typedef struct {
    uint32_t opcode;
    uint32_t arg;
    uint32_t flags;
    uint32_t response[4];
    void *data;
    size_t datalen;
    size_t buflen;
    size_t blklen;
    esp_err_t error;
    uint32_t timeout_ms;
} sdmmc_command_t;

typedef struct {
    unsigned cmd_index;
} sdmmc_hw_cmd_t;

typedef struct {
    uint32_t sdmmc_status;
    uint32_t dma_status;
} sdmmc_event_t;

typedef enum {
    SDMMC_IDLE,
    SDMMC_SENDING_CMD,
    SDMMC_SENDING_DATA,
    SDMMC_BUSY,
    SDMMC_SENDING_VOLTAGE_SWITCH,
    SDMMC_WAITING_VOLTAGE_SWITCH
} sdmmc_req_state_t;

typedef struct {
    struct {
        size_t capacity;
        size_t sector_size;
    } csd;

    struct {
        uint32_t command_timeout_ms;
        int slot;
        esp_err_t (*do_transaction)(
            int, sdmmc_command_t *);
    } host;

    uint32_t ocr;
    bool spi;
} sdmmc_card_t;

static int s_request_mutex;
static int s_pm_lock;
static bool s_is_app_cmd;

static struct {
    esp_err_t event_err;
    esp_err_t command_err;
    esp_err_t c2m_err;
    esp_err_t m2c_err;
    esp_err_t start_err;
    esp_err_t status_err;
    esp_err_t idle_err;
    esp_err_t diagnostic_err;

    bool busy_cleared;
    bool aligned;

    size_t written_blocks;

    unsigned take;
    unsigned give;
    unsigned pm_acquire;
    unsigned pm_release;
    unsigned c2m;
    unsigned m2c;
    unsigned prepare;
    unsigned start;
    unsigned events;
    unsigned dma_stop;
    unsigned busy_wait;
    unsigned status;
    unsigned idle;
    unsigned diagnostic;
    unsigned delay;
} sim;

static unsigned passed;

static void reset_sim(void)
{
    memset(&sim, 0, sizeof(sim));
    sim.busy_cleared = true;
    sim.aligned = true;
    s_is_app_cmd = false;
}

static void xSemaphoreTake(int mutex, uint32_t timeout)
{
    (void)mutex;
    assert(timeout == portMAX_DELAY);
    sim.take++;
}

static void xSemaphoreGive(int mutex)
{
    (void)mutex;
    sim.give++;
}

static void esp_pm_lock_acquire(int lock)
{
    (void)lock;
    sim.pm_acquire++;
}

static void esp_pm_lock_release(int lock)
{
    (void)lock;
    sim.pm_release++;
}

static esp_err_t handle_idle_state_events(void)
{
    return ESP_OK;
}

static void handle_voltage_switch_stage1(
    int slot, sdmmc_command_t *cmd)
{
    (void)slot;
    (void)cmd;
}

static sdmmc_hw_cmd_t make_hw_cmd(sdmmc_command_t *cmd)
{
    return (sdmmc_hw_cmd_t){.cmd_index = cmd->opcode};
}

static bool sdmmc_host_check_buffer_alignment(
    int slot, void *data, size_t len)
{
    (void)slot;
    (void)data;
    (void)len;
    return sim.aligned;
}

static esp_err_t esp_cache_msync(
    void *data, size_t len, unsigned flags)
{
    assert(data != NULL);
    assert(len != 0);

    if (flags == ESP_CACHE_MSYNC_FLAG_DIR_C2M) {
        sim.c2m++;
        return sim.c2m_err;
    }

    assert(flags == ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    sim.m2c++;
    return sim.m2c_err;
}

static void sdmmc_host_dma_prepare(
    void *data, size_t len, size_t block)
{
    assert(data != NULL);
    assert(len != 0);
    assert(block != 0);
    sim.prepare++;
}

static esp_err_t sdmmc_host_start_command(
    int slot, sdmmc_hw_cmd_t cmd, uint32_t arg)
{
    (void)slot;
    (void)cmd;
    (void)arg;
    sim.start++;
    return sim.start_err;
}

static esp_err_t sdmmc_host_wait_for_event(
    uint32_t timeout, sdmmc_event_t *event)
{
    (void)timeout;
    sim.events++;
    memset(event, 0, sizeof(*event));
    return sim.event_err;
}

static void sdmmc_host_dma_stop(void)
{
    sim.dma_stop++;
}

static esp_err_t process_events(
    int slot, sdmmc_event_t event,
    sdmmc_command_t *cmd,
    sdmmc_req_state_t *state,
    sdmmc_event_t *unhandled)
{
    (void)slot;
    (void)event;
    (void)unhandled;

    cmd->error = sim.command_err;
    *state = SDMMC_IDLE;

    return ESP_OK;
}

static bool wait_for_busy_cleared(uint32_t timeout)
{
    (void)timeout;
    sim.busy_wait++;
    return sim.busy_cleared;
}

static bool host_is_spi(sdmmc_card_t *card)
{
    return card->spi;
}

static esp_err_t sdmmc_send_cmd_send_status(
    sdmmc_card_t *card, uint32_t *status)
{
    (void)card;
    sim.status++;

    if (sim.status_err == ESP_OK)
        *status = 0;

    return sim.status_err;
}

static esp_err_t sdmmc_wait_for_idle(
    sdmmc_card_t *card, uint32_t status)
{
    (void)card;
    (void)status;
    sim.idle++;
    return sim.idle_err;
}

static esp_err_t sdmmc_send_cmd_num_of_written_blocks(
    sdmmc_card_t *card, size_t *count)
{
    (void)card;
    sim.diagnostic++;

    if (sim.diagnostic_err == ESP_OK)
        *count = sim.written_blocks;

    return sim.diagnostic_err;
}

static void vTaskDelay(unsigned ticks)
{
    assert(ticks == 1);
    sim.delay++;
}

/* Actual extracted ESP-IDF functions. */

#include SOURCE_FILE

static uint8_t buffer[8192];

static sdmmc_card_t card;

static void init_card(void)
{
    memset(&card, 0, sizeof(card));

    card.csd.capacity = 65536;
    card.csd.sector_size = 512;
    card.ocr = SD_OCR_SDHC_CAP;
    card.host.do_transaction = sdmmc_host_do_transaction;
}

static esp_err_t tx(bool data, bool wait_busy)
{
    sdmmc_command_t cmd = {
        .opcode = 17,
        .flags = wait_busy ? SCF_WAIT_BUSY : 0,
        .data = data ? buffer : NULL,
        .datalen = data ? 512 : 0,
        .buflen = data ? 512 : 0,
        .blklen = data ? 512 : 0,
        .timeout_ms = 1000
    };

    return sdmmc_send_cmd(&card, &cmd);
}

static esp_err_t wr(size_t blocks)
{
    return sdmmc_write_sectors_dma(
        &card, buffer, 10, blocks, blocks * 512);
}

static void check_locks(void)
{
    assert(sim.take == 1);
    assert(sim.give == 1);
    assert(sim.pm_acquire == 1);
    assert(sim.pm_release == 1);
}

static void result(
    const char *name,
    esp_err_t actual,
    esp_err_t expected)
{
    if (actual != expected) {
        fprintf(stderr,
            "%s FAIL actual=%d expected=%d\n",
            name, actual, expected);
        assert(actual == expected);
    }

    check_locks();

    printf("%s PASS result=%d\n", name, actual);
    passed++;
}

#define RESET() do { reset_sim(); init_card(); } while (0)

static void test_patched(void)
{
    RESET();
    result("TX-01", tx(true, false), ESP_OK);
    assert(sim.c2m == 1 && sim.m2c == 1);

    RESET();
    sim.event_err = ESP_ERR_TIMEOUT;
    result("TX-02", tx(true, false), ESP_ERR_TIMEOUT);
    assert(sim.dma_stop == 1 && sim.m2c == 1);

    RESET();
    sim.event_err = ESP_FAIL;
    result("TX-03", tx(true, false), ESP_FAIL);

    RESET();
    sim.m2c_err = ESP_ERR_INVALID_ARG;
    result("TX-04", tx(true, false), ESP_ERR_INVALID_ARG);

    RESET();
    sim.event_err = ESP_ERR_TIMEOUT;
    sim.m2c_err = ESP_ERR_INVALID_ARG;
    result("TX-05", tx(true, false), ESP_ERR_TIMEOUT);

    RESET();
    sim.busy_cleared = false;
    result("TX-06", tx(true, true), ESP_ERR_TIMEOUT);
    assert(sim.busy_wait == 1);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    result("TX-07", tx(true, false), ESP_ERR_INVALID_CRC);

    RESET();
    sim.c2m_err = ESP_ERR_INVALID_ARG;
    result("TX-08", tx(true, false), ESP_ERR_INVALID_ARG);
    assert(sim.prepare == 0 && sim.start == 0);
    assert(sim.m2c == 0);

    RESET();
    sim.start_err = ESP_FAIL;
    result("TX-09", tx(true, false), ESP_FAIL);
    assert(sim.events == 0 && sim.m2c == 0);

    RESET();
    result("TX-10", tx(false, false), ESP_OK);
    assert(sim.c2m == 0 && sim.m2c == 0);
    assert(sim.prepare == 0);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    sim.m2c_err = ESP_ERR_INVALID_ARG;
    result("TX-11", tx(true, false), ESP_ERR_INVALID_ARG);

    RESET();
    sim.aligned = false;
    result("TX-12", tx(true, false), ESP_ERR_INVALID_ARG);
    assert(sim.prepare == 0 && sim.start == 0);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    result("WR-01", wr(4), ESP_ERR_INVALID_CRC);
    assert(sim.diagnostic == 1);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    sim.diagnostic_err = ESP_ERR_NO_MEM;
    result("WR-02", wr(4), ESP_ERR_INVALID_CRC);
    assert(sim.diagnostic == 1);

    RESET();
    sim.command_err = ESP_ERR_TIMEOUT;
    sim.written_blocks = 2;
    result("WR-03", wr(4), ESP_ERR_TIMEOUT);
    assert(sim.diagnostic == 1);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    result("WR-04", wr(1), ESP_ERR_INVALID_CRC);
    assert(sim.diagnostic == 0);

    RESET();
    result("WR-05", wr(4), ESP_OK);
    assert(sim.diagnostic == 0 && sim.idle == 1);

    RESET();
    sim.idle_err = ESP_ERR_TIMEOUT;
    result("WR-06", wr(4), ESP_ERR_TIMEOUT);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    sim.status_err = ESP_ERR_TIMEOUT;
    result("WR-07", wr(4), ESP_ERR_INVALID_CRC);
    assert(sim.status == 1);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    sim.idle_err = ESP_ERR_TIMEOUT;
    result("WR-08", wr(4), ESP_ERR_INVALID_CRC);

    RESET();
    result("WR-09", wr(1), ESP_OK);
    assert(sim.diagnostic == 0);

    RESET();
    card.spi = true;
    sim.command_err = ESP_ERR_INVALID_CRC;
    result("WR-10", wr(4), ESP_ERR_INVALID_CRC);
    assert(sim.delay == 1 && sim.diagnostic == 1);
    assert(sim.idle == 0);

    assert(passed == 22);
    printf("PATCHED_TESTS_PASSED=%u/22\n", passed);
}

static void test_original(void)
{
    RESET();
    sim.event_err = ESP_ERR_TIMEOUT;
    result("NEG-01", tx(true, false), ESP_OK);

    RESET();
    sim.event_err = ESP_ERR_TIMEOUT;
    sim.m2c_err = ESP_ERR_INVALID_ARG;
    result("NEG-02", tx(true, false), ESP_ERR_INVALID_ARG);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    result("NEG-03", wr(4), ESP_OK);

    RESET();
    sim.command_err = ESP_ERR_INVALID_CRC;
    sim.diagnostic_err = ESP_ERR_NO_MEM;
    result("NEG-04", wr(4), ESP_ERR_NO_MEM);

    assert(passed == 4);
    printf("ORIGINAL_DEFECTS_REPRODUCED=%u/4\n", passed);
}

int main(void)
{
#if PATCHED
    test_patched();
#else
    test_original();
#endif
    return 0;
}
