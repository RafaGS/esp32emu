/*
 * Reuse the verified deterministic integration fixture.
 * No production implementation is replaced.
 */

#define main existing_integration_main
#include "test_hid_dispatch_integration.c"
#undef main

static fixture_t fixture;

void bridge_init(int publish, int running)
{
    init_fixture(
        &fixture,
        publish != 0,
        running != 0
    );
}

void bridge_publish(void)
{
    emu_hid_requester_publish(
        &fixture.requester,
        &fixture.runtime.adapter,
        clock_us,
        wait_owner,
        &fixture
    );
}

void bridge_enter(void)
{
    emu_hid_runtime_enter(&fixture.runtime);
}

void bridge_leave(void)
{
    emu_hid_runtime_leave(&fixture.runtime);
}

void bridge_service(void)
{
    owner_service(&fixture);
}

void bridge_advance(uint64_t delta)
{
    fixture.now += delta;
    owner_service(&fixture);
}

void bridge_mode(unsigned mode)
{
    assert(mode <= SERVICE_CLOSE_AFTER_EXECUTION);
    fixture.mode = (service_mode_t)mode;
}

unsigned bridge_edges(void)
{
    return fixture.edges;
}

unsigned bridge_calls(void)
{
    return fixture.calls;
}

unsigned bridge_observed(unsigned usage)
{
    assert(usage < 256u);
    return fixture.observed[usage];
}

uint64_t bridge_session(void)
{
    return fixture.runtime.adapter.manager.session;
}

void bridge_clean(void)
{
    clean(&fixture);
}

int bridge_physical(
    const uint8_t *report,
    size_t count
)
{
    emu_hid_physical_t *p =
        &fixture.runtime.physical;

    emu_hid_physical_result_t result =
        emu_hid_physical_publish(
            p,
            1u,
            emu_hid_physical_epoch(p),
            emu_hid_physical_generation(p, 1u),
            report,
            count
        );

    owner_service(&fixture);

    return result == EMU_HID_PHYSICAL_OK;
}

int bridge_exchange(
    const char *line,
    size_t length,
    char *output,
    size_t capacity
)
{
    emu_hid_reply_t reply;

    if (!emu_hid_dispatch(
            &fixture.dispatch,
            line,
            length,
            &reply
        )) {
        return 0;
    }

    if (reply.length >= capacity) {
        return -1;
    }

    memcpy(output, reply.text, reply.length);
    output[reply.length] = '\0';

    return (int)reply.length;
}

/*
 * Read-only observation of the deterministic fixture.
 * No changes to runtime, requester or manager behavior.
 */

uint64_t bridge_now_us(void)
{
    return fixture.now;
}

uint64_t bridge_last_activity_us(void)
{
    return fixture.runtime.adapter.manager.last_activity_us;
}
