#include "hid_physical.h"

#include <limits.h>
#include <string.h>

_Static_assert(
    ATOMIC_INT_LOCK_FREE == 2,
    "Physical HID requires lock-free unsigned atomics"
);

_Static_assert(
    (EMU_HID_PHYSICAL_CAPACITY &
     (EMU_HID_PHYSICAL_CAPACITY - 1u)) == 0u,
    "Queue capacity must be a power of two"
);

static bool valid_source(unsigned source)
{
    return source != EMU_HID_VIRTUAL_SOURCE &&
           source < EMU_HID_SOURCES;
}

static bool valid_usage(unsigned usage)
{
    return (usage >= 0x04u && usage <= 0xA4u) ||
           (usage >= 0xE0u && usage <= 0xE7u);
}

void emu_hid_physical_init(emu_hid_physical_t *p)
{
    atomic_init(&p->epoch, 0u);

    for (unsigned i = 0;
         i < EMU_HID_SOURCES - 1u;
         i++) {
        emu_hid_physical_source_t *s = &p->sources[i];

        atomic_init(&s->head, 0u);
        atomic_init(&s->tail, 0u);
        atomic_init(&s->generation, 1u);

        s->observed_generation = 1u;

        memset(s->reports, 0, sizeof(s->reports));
    }
}

unsigned emu_hid_physical_epoch(
    const emu_hid_physical_t *p
)
{
    return atomic_load_explicit(
        &p->epoch, memory_order_acquire
    );
}

bool emu_hid_physical_open(emu_hid_physical_t *p)
{
    unsigned epoch = emu_hid_physical_epoch(p);

    if ((epoch & 1u) != 0u) {
        return true;
    }

    if (epoch >= UINT_MAX - 1u) {
        return false;
    }

    atomic_store_explicit(
        &p->epoch, epoch + 1u, memory_order_release
    );

    return true;
}

void emu_hid_physical_close(emu_hid_physical_t *p)
{
    unsigned epoch = emu_hid_physical_epoch(p);

    if ((epoch & 1u) != 0u) {
        atomic_store_explicit(
            &p->epoch,
            epoch + 1u,
            memory_order_release
        );
    }
}

unsigned emu_hid_physical_generation(
    const emu_hid_physical_t *p,
    unsigned source
)
{
    if (!valid_source(source)) {
        return 0u;
    }

    return atomic_load_explicit(
        &p->sources[source - 1u].generation,
        memory_order_acquire
    );
}

emu_hid_physical_result_t emu_hid_physical_invalidate(
    emu_hid_physical_t *p,
    unsigned source
)
{
    if (!valid_source(source)) {
        return EMU_HID_PHYSICAL_INVALID;
    }

    emu_hid_physical_source_t *s =
        &p->sources[source - 1u];

    unsigned generation = atomic_load_explicit(
        &s->generation, memory_order_relaxed
    );

    if (generation == UINT_MAX) {
        return EMU_HID_PHYSICAL_EXHAUSTED;
    }

    generation++;

    atomic_store_explicit(
        &s->generation,
        generation,
        memory_order_release
    );

    return generation == UINT_MAX
        ? EMU_HID_PHYSICAL_EXHAUSTED
        : EMU_HID_PHYSICAL_OK;
}

emu_hid_physical_result_t emu_hid_physical_publish(
    emu_hid_physical_t *p,
    unsigned source,
    unsigned epoch,
    unsigned generation,
    const uint8_t *usages,
    size_t count
)
{
    if (!valid_source(source) ||
        count > EMU_HID_MAX_HELD ||
        (count != 0u && usages == NULL)) {
        return EMU_HID_PHYSICAL_INVALID;
    }

    for (size_t i = 0; i < count; i++) {
        if (!valid_usage(usages[i])) {
            return EMU_HID_PHYSICAL_INVALID;
        }
    }

    unsigned current_epoch =
        emu_hid_physical_epoch(p);

    if ((current_epoch & 1u) == 0u) {
        return EMU_HID_PHYSICAL_CLOSED;
    }

    if (epoch != current_epoch) {
        return EMU_HID_PHYSICAL_STALE;
    }

    emu_hid_physical_source_t *s =
        &p->sources[source - 1u];

    unsigned current_generation =
        emu_hid_physical_generation(p, source);

    if (current_generation == UINT_MAX) {
        return EMU_HID_PHYSICAL_EXHAUSTED;
    }

    if (generation != current_generation) {
        return EMU_HID_PHYSICAL_STALE;
    }

    unsigned head = atomic_load_explicit(
        &s->head, memory_order_relaxed
    );

    unsigned tail = atomic_load_explicit(
        &s->tail, memory_order_acquire
    );

    if (head - tail >= EMU_HID_PHYSICAL_CAPACITY) {
        emu_hid_physical_result_t result =
            emu_hid_physical_invalidate(p, source);

        return result == EMU_HID_PHYSICAL_EXHAUSTED
            ? result
            : EMU_HID_PHYSICAL_OVERFLOW;
    }

    emu_hid_physical_report_t *report =
        &s->reports[
            head & (EMU_HID_PHYSICAL_CAPACITY - 1u)
        ];

    report->epoch = epoch;
    report->generation = generation;
    report->count = count;

    if (count != 0u) {
        memcpy(report->usages, usages, count);
    }

    atomic_store_explicit(
        &s->head, head + 1u, memory_order_release
    );

    return EMU_HID_PHYSICAL_OK;
}

bool emu_hid_physical_service(
    emu_hid_physical_t *p,
    emu_hid_manager_t *manager,
    unsigned source
)
{
    if (!valid_source(source)) {
        return false;
    }

    emu_hid_physical_source_t *s =
        &p->sources[source - 1u];

    unsigned generation =
        emu_hid_physical_generation(p, source);

    bool recovered = false;

    if (generation != s->observed_generation) {
        (void)emu_hid_source_release(manager, source);

        s->observed_generation = generation;
        recovered = true;
    }

    unsigned tail = atomic_load_explicit(
        &s->tail, memory_order_relaxed
    );

    unsigned head = atomic_load_explicit(
        &s->head, memory_order_acquire
    );

    if (tail == head) {
        return recovered;
    }

    emu_hid_physical_report_t report =
        s->reports[
            tail & (EMU_HID_PHYSICAL_CAPACITY - 1u)
        ];

    atomic_store_explicit(
        &s->tail, tail + 1u, memory_order_release
    );

    unsigned epoch = emu_hid_physical_epoch(p);

    unsigned latest_generation =
        emu_hid_physical_generation(p, source);

    if (latest_generation != s->observed_generation) {
        (void)emu_hid_source_release(manager, source);

        s->observed_generation = latest_generation;
    }

    if ((epoch & 1u) == 0u ||
        report.epoch != epoch ||
        report.generation != latest_generation ||
        latest_generation == UINT_MAX) {
        return true;
    }

    emu_hid_result_t result =
        emu_hid_source_reconcile(
            manager,
            source,
            report.usages,
            report.count
        );

    if (result != EMU_HID_OK) {
        (void)emu_hid_source_release(manager, source);
    }

    return true;
}
