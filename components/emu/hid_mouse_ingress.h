#ifndef EMU_HID_MOUSE_INGRESS_H
#define EMU_HID_MOUSE_INGRESS_H
#include "hid_physical.h"
#include "hid_mouse_owner.h"

/* One SPSC ring per physical mouse source (1..15). Producer exclusively
 * owns head and generation; owner exclusively owns tail and handle.
 * All use the existing physical keyboard lifecycle epoch, not a second gate.
 * Initialization is unpublished, once. Never reset reachable storage. */
#define EMU_MOUSE_INGRESS_CAPACITY 8u
typedef enum {
    EMU_MOUSE_INGRESS_OK=0, EMU_MOUSE_INGRESS_INVALID, EMU_MOUSE_INGRESS_CLOSED,
    EMU_MOUSE_INGRESS_STALE, EMU_MOUSE_INGRESS_OVERFLOW, EMU_MOUSE_INGRESS_EXHAUSTED
} emu_mouse_ingress_result_t;
typedef struct { unsigned epoch,generation; } emu_mouse_ingress_token_t;
typedef struct {
    emu_mouse_ingress_token_t token;
    int16_t dx,dy;
    uint8_t mask;
} emu_mouse_ingress_report_t;
typedef struct {
    _Atomic unsigned head,tail,generation;
    unsigned observed_generation,observed_epoch;
    emu_mouse_handle_t handle;
    bool attached;
    _Atomic unsigned owner_exhausted;
    emu_mouse_ingress_report_t reports[EMU_MOUSE_INGRESS_CAPACITY];
} emu_mouse_ingress_source_t;
typedef struct {
    const emu_hid_physical_t *gate;
    emu_mouse_owner_t *owner;
    emu_mouse_ingress_source_t sources[EMU_MOUSE_SOURCES-1u];
} emu_mouse_ingress_t;
typedef enum {EMU_MOUSE_INGRESS_IDLE=0,EMU_MOUSE_INGRESS_WORK,
              EMU_MOUSE_INGRESS_FATAL} emu_mouse_ingress_service_t;

void emu_mouse_ingress_init(emu_mouse_ingress_t *p,const emu_hid_physical_t *gate,emu_mouse_owner_t *owner);
/* Designated producer only. Capture at acquisition boundary; never stamp
 * a stale report with a newly read token. Invalidate on disconnect/overflow;
 * new generation must be deliberately acquired by the producer. */
emu_mouse_ingress_result_t emu_mouse_ingress_capture(const emu_mouse_ingress_t *p,unsigned slot,emu_mouse_ingress_token_t *out);
emu_mouse_ingress_result_t emu_mouse_ingress_invalidate(emu_mouse_ingress_t *p,unsigned slot);
emu_mouse_ingress_result_t emu_mouse_ingress_publish(emu_mouse_ingress_t *p,unsigned slot,
    emu_mouse_ingress_token_t token,int dx,int dy,unsigned mask);
/* Owner only. One dequeued report per call, at most two motion callbacks
 * for signed 8-bit -128 normalization, plus any generation release.
 * Epoch changes require the runtime to have retired all physical handles.
 * FATAL must close/quarantine the combined runtime before further service. */
emu_mouse_ingress_service_t emu_mouse_ingress_service(emu_mouse_ingress_t *p,unsigned slot);
#endif
