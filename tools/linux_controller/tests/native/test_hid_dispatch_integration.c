#include "hid_dispatch.h"
#include "hid_runtime.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define BOOT UINT64_C(0x8F13A621B39C045E)

typedef enum {
    SERVICE_NORMAL,
    SERVICE_STOPPED,
    SERVICE_EXECUTE_THEN_TIMEOUT,
    SERVICE_CLOSE_AFTER_EXECUTION
} service_mode_t;

typedef struct {
    emu_hid_runtime_t runtime;
    emu_hid_requester_t requester;
    emu_hid_dispatch_t dispatch;

    uint64_t now;
    service_mode_t mode;

    bool observed[256];
    unsigned edges;
    unsigned calls;
    unsigned waits;
} fixture_t;

static void emit(
    void *context,
    uint8_t usage,
    bool pressed
)
{
    fixture_t *f = context;

    assert(f->observed[usage] != pressed);

    f->observed[usage] = pressed;
    ++f->edges;
}

static uint64_t clock_us(void *context)
{
    fixture_t *f = context;
    return f->now;
}

static void owner_service(fixture_t *f)
{
    emu_hid_runtime_service(&f->runtime, f->now);
}

/*
 * Cooperative scheduling for deterministic tests.
 * No concurrent access occurs in this fixture.
 * The callback represents an owner scheduling point.
 */
static void wait_owner(void *context)
{
    fixture_t *f = context;
    ++f->waits;

    switch (f->mode) {
    case SERVICE_NORMAL:
        f->now += UINT64_C(1000);
        owner_service(f);
        break;

    case SERVICE_STOPPED:
        f->now += EMU_HID_REQUEST_TIMEOUT_US;
        break;

    case SERVICE_EXECUTE_THEN_TIMEOUT:
        owner_service(f);
        f->now += EMU_HID_REQUEST_TIMEOUT_US;
        break;

    case SERVICE_CLOSE_AFTER_EXECUTION:
        owner_service(f);
        emu_hid_runtime_leave(&f->runtime);
        f->now += UINT64_C(1000);
        break;
    }
}

static emu_hid_call_result_t call_real(
    void *context,
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    uint64_t timeout
)
{
    fixture_t *f = context;

    assert(timeout == EMU_HID_REQUEST_TIMEOUT_US);
    ++f->calls;

    return emu_hid_requester_call(
        &f->requester,
        request,
        response,
        timeout
    );
}

static void init_fixture(
    fixture_t *f,
    bool publish,
    bool running
)
{
    memset(f, 0, sizeof(*f));

    atomic_init(&f->requester.ready, 0u);
    atomic_init(&f->requester.caller_active, 0u);

    f->now = UINT64_C(1000000);
    f->mode = SERVICE_NORMAL;

    emu_hid_runtime_init(
        &f->runtime, emit, f
    );

    f->dispatch = (emu_hid_dispatch_t){
        .managed = true,
        .boot_id = BOOT,
        .call = call_real,
        .context = f
    };

    if (publish) {
        emu_hid_requester_publish(
            &f->requester,
            &f->runtime.adapter,
            clock_us,
            wait_owner,
            f
        );
    }

    if (running) {
        emu_hid_runtime_enter(&f->runtime);
    }
}

static void expect(
    fixture_t *f,
    const char *line,
    const char *expected
)
{
    emu_hid_reply_t reply;

    assert(emu_hid_dispatch(
        &f->dispatch,
        line,
        strlen(line),
        &reply
    ));

    if (strcmp(reply.text, expected) != 0) {
        fprintf(stderr,
            "COMMAND=%s\nEXPECTED=%sACTUAL=%s",
            line, expected, reply.text);
    }

    assert(strcmp(reply.text, expected) == 0);
    assert(reply.length == strlen(expected));
    assert(reply.text[reply.length] == '\0');
}

static void token(char out[33], uint64_t session)
{
    int n = snprintf(
        out, 33,
        "%016" PRIX64 "%016" PRIX64,
        BOOT, session
    );

    assert(n == 32);
}

static void begin(fixture_t *f, uint64_t session)
{
    char id[33];
    char expected[64];

    token(id, session);

    int n = snprintf(
        expected, sizeof(expected),
        "EMUHID SESSION %s\n", id
    );

    assert(n > 0);
    assert((size_t)n < sizeof(expected));

    expect(f, "H B", expected);
}

static void session_command(
    fixture_t *f,
    char op,
    uint64_t session,
    const char *expected
)
{
    char id[33];
    char line[64];

    token(id, session);

    int n = snprintf(
        line, sizeof(line),
        "H %c %s", op, id
    );

    assert(n > 0);
    assert((size_t)n < sizeof(line));

    expect(f, line, expected);
}

static void key_command(
    fixture_t *f,
    uint64_t session,
    unsigned usage,
    bool pressed,
    const char *expected
)
{
    char id[33];
    char line[64];

    token(id, session);

    int n = snprintf(
        line, sizeof(line),
        "H %c %s %02X",
        pressed ? 'D' : 'U',
        id, usage
    );

    assert(n > 0);
    assert((size_t)n < sizeof(line));

    expect(f, line, expected);
}

static void clean(const fixture_t *f)
{
    const emu_hid_manager_t *m =
        &f->runtime.adapter.manager;

    assert(m->session == 0u);

    for (unsigned i = 0; i < 256u; ++i) {
        assert(!f->observed[i]);
        assert(m->owners[i] == 0u);
    }

    for (unsigned i = 0;
         i < EMU_HID_SOURCES; ++i) {
        assert(m->held[i] == 0u);
    }
}

static void test_readiness(void)
{
    fixture_t f;

    init_fixture(&f, false, false);

    expect(&f, "H ?", "EMUHID VERSION 1 MANAGED\n");
    expect(&f, "H B", "EMUHID ERROR NOT_READY\n");

    assert(f.edges == 0u);

    emu_hid_requester_publish(
        &f.requester,
        &f.runtime.adapter,
        clock_us,
        wait_owner,
        &f
    );

    expect(&f, "H B", "EMUHID ERROR BLOCKED\n");

    emu_hid_runtime_enter(&f.runtime);
    begin(&f, 1u);

    session_command(&f, 'E', 1u, "EMUHID OK\n");
    clean(&f);

    puts("PASS readiness");
}

static void test_session(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);
    expect(&f, "H B", "EMUHID ERROR BUSY\n");

    key_command(&f, 1u, 4u, true, "EMUHID OK\n");
    key_command(&f, 1u, 4u, true, "EMUHID OK\n");

    assert(f.edges == 1u);
    assert(f.observed[4]);

    key_command(&f, 1u, 4u, false, "EMUHID OK\n");
    key_command(&f, 1u, 4u, false, "EMUHID OK\n");

    assert(f.edges == 2u);

    key_command(&f, 1u, 5u, true, "EMUHID OK\n");
    session_command(&f, 'R', 1u, "EMUHID OK\n");

    assert(f.edges == 4u);
    assert(f.runtime.adapter.manager.session == 1u);

    session_command(&f, 'P', 1u, "EMUHID OK\n");
    session_command(&f, 'E', 1u, "EMUHID OK\n");

    clean(&f);

    key_command(&f, 1u, 4u, true,
        "EMUHID ERROR STALE_SESSION\n");

    begin(&f, 2u);
    session_command(&f, 'E', 2u, "EMUHID OK\n");

    clean(&f);

    puts("PASS session");
}

static void test_lease(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);
    key_command(&f, 1u, 4u, true, "EMUHID OK\n");

    f.now += EMU_HID_LEASE_US / 2u;
    session_command(&f, 'P', 1u, "EMUHID OK\n");

    f.now += EMU_HID_LEASE_US / 2u;
    owner_service(&f);

    assert(f.observed[4]);

    f.now += EMU_HID_LEASE_US;
    owner_service(&f);

    assert(f.edges == 2u);
    clean(&f);

    session_command(&f, 'P', 1u,
        "EMUHID ERROR STALE_SESSION\n");

    begin(&f, 2u);
    session_command(&f, 'E', 2u, "EMUHID OK\n");

    clean(&f);

    puts("PASS lease");
}

static void test_shared_ownership(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);

    key_command(&f, 1u, 4u, true, "EMUHID OK\n");

    emu_hid_physical_t *p = &f.runtime.physical;
    const uint8_t report[] = {4u, 5u};

    unsigned epoch = emu_hid_physical_epoch(p);
    unsigned generation =
        emu_hid_physical_generation(p, 1u);

    assert(emu_hid_physical_publish(
        p, 1u, epoch, generation,
        report, sizeof(report)
    ) == EMU_HID_PHYSICAL_OK);

    owner_service(&f);

    assert(f.edges == 2u);
    assert(f.observed[4]);
    assert(f.observed[5]);

    session_command(&f, 'E', 1u, "EMUHID OK\n");

    assert(f.edges == 2u);
    assert(f.observed[4]);
    assert(f.observed[5]);

    assert(emu_hid_physical_publish(
        p, 1u, epoch, generation,
        NULL, 0u
    ) == EMU_HID_PHYSICAL_OK);

    owner_service(&f);

    assert(f.edges == 4u);
    clean(&f);

    puts("PASS shared_ownership");
}

static void test_lifecycle(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);
    key_command(&f, 1u, 4u, true, "EMUHID OK\n");

    emu_hid_runtime_leave(&f.runtime);

    assert(f.edges == 2u);
    clean(&f);

    expect(&f, "H B", "EMUHID ERROR BLOCKED\n");

    emu_hid_runtime_enter(&f.runtime);
    begin(&f, 2u);

    key_command(&f, 1u, 4u, true,
        "EMUHID ERROR STALE_SESSION\n");

    assert(f.edges == 2u);

    key_command(&f, 2u, 4u, true, "EMUHID OK\n");
    session_command(&f, 'E', 2u, "EMUHID OK\n");

    assert(f.edges == 4u);
    clean(&f);

    puts("PASS lifecycle");
}

static void test_foreign_boot(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);

    unsigned calls = f.calls;

    expect(&f,
        "H D 00000000000000010000000000000001 04",
        "EMUHID ERROR STALE_SESSION\n");

    assert(f.calls == calls);
    assert(f.edges == 0u);

    session_command(&f, 'E', 1u, "EMUHID OK\n");
    clean(&f);

    puts("PASS foreign_boot");
}

static void test_timeout_pending(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);
    key_command(&f, 1u, 4u, true, "EMUHID OK\n");

    f.mode = SERVICE_STOPPED;

    unsigned calls = f.calls;

    key_command(&f, 1u, 5u, true,
        "EMUHID ERROR TIMEOUT_UNCERTAIN\n");

    assert(f.calls == calls + 1u);
    assert(f.edges == 1u);
    assert(!f.observed[5]);

    f.mode = SERVICE_NORMAL;
    owner_service(&f);

    assert(f.edges == 2u);
    clean(&f);

    begin(&f, 2u);
    session_command(&f, 'E', 2u, "EMUHID OK\n");
    clean(&f);

    puts("PASS timeout_pending");
}

static void test_timeout_executed(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);

    f.mode = SERVICE_EXECUTE_THEN_TIMEOUT;

    unsigned calls = f.calls;

    key_command(&f, 1u, 4u, true,
        "EMUHID ERROR TIMEOUT_UNCERTAIN\n");

    assert(f.calls == calls + 1u);
    assert(f.edges == 1u);
    assert(f.observed[4]);

    f.mode = SERVICE_NORMAL;
    owner_service(&f);

    assert(f.edges == 2u);
    clean(&f);

    begin(&f, 2u);
    session_command(&f, 'E', 2u, "EMUHID OK\n");
    clean(&f);

    puts("PASS timeout_executed");
}

static void test_response_epoch(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    begin(&f, 1u);

    f.mode = SERVICE_CLOSE_AFTER_EXECUTION;

    key_command(&f, 1u, 4u, true,
        "EMUHID ERROR STALE_SESSION\n");

    assert(f.edges == 2u);
    clean(&f);

    f.mode = SERVICE_NORMAL;

    emu_hid_runtime_enter(&f.runtime);
    begin(&f, 2u);
    session_command(&f, 'E', 2u, "EMUHID OK\n");

    clean(&f);

    puts("PASS response_epoch");
}

static void test_repeated_lifecycle(void)
{
    fixture_t f;
    init_fixture(&f, true, true);

    for (uint64_t i = 1u; i <= 10000u; ++i) {
        begin(&f, i);

        key_command(&f, i, 4u, true,
            "EMUHID OK\n");

        key_command(&f, i, 4u, false,
            "EMUHID OK\n");

        key_command(&f, i, 5u, true,
            "EMUHID OK\n");

        emu_hid_runtime_leave(&f.runtime);
        clean(&f);

        emu_hid_runtime_enter(&f.runtime);

        key_command(&f, i, 5u, true,
            "EMUHID ERROR STALE_SESSION\n");
    }

    assert(f.edges == 40000u);
    assert(f.calls == 50000u);

    emu_hid_runtime_leave(&f.runtime);
    clean(&f);

    puts("LIFECYCLE_CYCLES=10000");
    puts("LIFECYCLE_CALLBACK_EDGES=40000");
    puts("LIFECYCLE_REQUESTS=50000");
    puts("PASS repeated_lifecycle");
}

int main(void)
{
    test_readiness();
    test_session();
    test_lease();
    test_shared_ownership();
    test_lifecycle();
    test_foreign_boot();
    test_timeout_pending();
    test_timeout_executed();
    test_response_epoch();
    test_repeated_lifecycle();

    puts("HID_DISPATCH_INTEGRATION_GROUPS=10");
    puts("HID_DISPATCH_INTEGRATION_PASSED");

    return 0;
}
