#include "hid_dispatch.h"
#include "hid_mouse_session.h"

#include <string.h>

static bool reply_text(
    emu_hid_reply_t *reply,
    const char *text
)
{
    size_t n = strlen(text);

    if (n >= sizeof(reply->text)) {
        return false;
    }

    memcpy(reply->text, text, n + 1u);
    reply->length = n;
    return true;
}

static void hex64(char *out, uint64_t value)
{
    static const char digits[] = "0123456789ABCDEF";

    for (unsigned i = 0; i < 16u; ++i) {
        out[15u - i] =
            digits[(unsigned)(value & UINT64_C(15))];
        value >>= 4;
    }
}

static bool session_reply(
    emu_hid_reply_t *reply,
    uint64_t boot,
    uint64_t session
)
{
    static const char prefix[] = "EMUHID SESSION ";
    const size_t n = sizeof(prefix) - 1u;

    if (boot == 0u || session == 0u) {
        return reply_text(
            reply, "EMUHID ERROR INTERNAL\n"
        );
    }

    memcpy(reply->text, prefix, n);
    hex64(reply->text + n, boot);
    hex64(reply->text + n + 16u, session);

    reply->text[n + 32u] = '\n';
    reply->text[n + 33u] = '\0';
    reply->length = n + 33u;

    return true;
}

static const char *manager_error(
    emu_hid_result_t result
)
{
    switch (result) {
    case EMU_HID_INVALID:
        return "EMUHID ERROR INVALID\n";
    case EMU_HID_BLOCKED:
        return "EMUHID ERROR BLOCKED\n";
    case EMU_HID_STALE_SESSION:
        return "EMUHID ERROR STALE_SESSION\n";
    case EMU_HID_LIMIT:
        return "EMUHID ERROR LIMIT\n";
    case EMU_HID_EXHAUSTED:
        return "EMUHID ERROR EXHAUSTED\n";
    case EMU_HID_BUSY:
        return "EMUHID ERROR BUSY\n";
    default:
        return "EMUHID ERROR INTERNAL\n";
    }
}

bool emu_hid_dispatch(
    const emu_hid_dispatch_t *dispatch,
    const char *line,
    size_t length,
    emu_hid_reply_t *reply
)
{
    if (reply == NULL) {
        return false;
    }

    *reply = (emu_hid_reply_t){0};

    if (dispatch == NULL) {
        return false;
    }

    emu_hid_command_t command;

    emu_hid_parse_result_t parsed =
        emu_hid_protocol_parse(
            line, length, &command
        );

    if (parsed == EMU_HID_PARSE_NOT_HID) {
        return false;
    }

    if (parsed != EMU_HID_PARSE_OK) {
        return reply_text(
            reply, "EMUHID ERROR INVALID\n"
        );
    }

    if (command.capabilities) {
        return reply_text(
            reply,
            dispatch->managed
                ? "EMUHID VERSION 1 MANAGED\n"
                : "EMUHID VERSION 1 LEGACY\n"
        );
    }

    if (!dispatch->managed) {
        return reply_text(
            reply, "EMUHID ERROR DISABLED\n"
        );
    }

    if (dispatch->boot_id == 0u ||
        dispatch->call == NULL) {
        return reply_text(
            reply, "EMUHID ERROR NOT_READY\n"
        );
    }

    if (command.request.operation != EMU_HID_OP_BEGIN &&
        command.boot_id != dispatch->boot_id) {
        return reply_text(
            reply, "EMUHID ERROR STALE_SESSION\n"
        );
    }

    emu_hid_response_t response = {0};

    /* Fail closed if a broken callback does not fill response. */
    response.result = EMU_HID_INVALID;

    emu_hid_call_result_t result = dispatch->call(
        dispatch->context,
        &command.request,
        &response,
        EMU_HID_REQUEST_TIMEOUT_US
    );

    switch (result) {
    case EMU_HID_CALL_COMPLETED:
        break;
    case EMU_HID_CALL_NOT_READY:
        return reply_text(
            reply, "EMUHID ERROR NOT_READY\n"
        );
    case EMU_HID_CALL_BUSY:
        return reply_text(
            reply, "EMUHID ERROR BUSY\n"
        );
    case EMU_HID_CALL_INVALID:
        return reply_text(
            reply, "EMUHID ERROR INVALID\n"
        );
    case EMU_HID_CALL_TIMEOUT_UNCERTAIN:
        return reply_text(
            reply, "EMUHID ERROR TIMEOUT_UNCERTAIN\n"
        );
    case EMU_HID_CALL_CLOCK_ERROR:
        return reply_text(
            reply, "EMUHID ERROR CLOCK_ERROR\n"
        );
    case EMU_HID_CALL_RECOVERY_ERROR:
        return reply_text(
            reply, "EMUHID ERROR RECOVERY_ERROR\n"
        );
    default:
        return reply_text(
            reply, "EMUHID ERROR INTERNAL\n"
        );
    }

    if (response.result != EMU_HID_OK) {
        return reply_text(
            reply, manager_error(response.result)
        );
    }

    if (command.request.operation == EMU_HID_OP_BEGIN) {
        return session_reply(
            reply,
            dispatch->boot_id,
            response.session
        );
    }

    return reply_text(reply, "EMUHID OK\n");
}

static bool same_mouse_command(const emu_mouse_command_t *a, const emu_mouse_command_t *b)
{
    return a->op==b->op && a->boot_id==b->boot_id && a->session==b->session &&
        a->sequence==b->sequence && a->dx==b->dx && a->dy==b->dy && a->mask==b->mask;
}

static bool extension_error(emu_hid_reply_t *reply, const emu_mouse_command_t *cmd,
    emu_mouse_error_t err)
{
    if (cmd->op == EMU_MOUSE_OP_REPORT) {
        emu_mouse_reply_t wire;
        if (!emu_mouse_reply_error(cmd,err,&wire)) return false;
        return reply_text(reply,wire.text);
    }
    /* Activation has no sequence; no invented correlated A grammar. */
    switch(err) {
    case EMU_MOUSE_ERROR_INVALID: return reply_text(reply,"EMUHID ERROR INVALID\n");
    case EMU_MOUSE_ERROR_STALE_SESSION:
    case EMU_MOUSE_ERROR_EXPIRED: return reply_text(reply,"EMUHID ERROR STALE_SESSION\n");
    case EMU_MOUSE_ERROR_DISABLED: return reply_text(reply,"EMUHID ERROR DISABLED\n");
    case EMU_MOUSE_ERROR_EXHAUSTED: return reply_text(reply,"EMUHID ERROR EXHAUSTED\n");
    case EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN: return reply_text(reply,"EMUHID ERROR RECOVERY_ERROR\n");
    default: return reply_text(reply,"EMUHID ERROR INTERNAL\n");
    }
}
static emu_mouse_error_t combined_error(emu_combined_status_t s)
{
    switch(s) {
    case EMU_COMBINED_INVALID: return EMU_MOUSE_ERROR_INVALID;
    case EMU_COMBINED_STALE: return EMU_MOUSE_ERROR_STALE_SESSION;
    case EMU_COMBINED_SEQUENCE: return EMU_MOUSE_ERROR_SEQUENCE;
    case EMU_COMBINED_EXHAUSTED: return EMU_MOUSE_ERROR_EXHAUSTED;
    case EMU_COMBINED_DISABLED:
    case EMU_COMBINED_BLOCKED: return EMU_MOUSE_ERROR_DISABLED;
    case EMU_COMBINED_EXPIRED: return EMU_MOUSE_ERROR_EXPIRED;
    case EMU_COMBINED_UNCERTAIN: return EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN;
    default: return EMU_MOUSE_ERROR_INTERNAL;
    }
}

bool emu_hid_mouse_dispatch_reply(const emu_mouse_command_t *cmd,
    emu_hid_call_result_t call, const emu_hid_mouse_response_t *response,
    emu_hid_reply_t *reply)
{
    if (!reply) return false;
    *reply=(emu_hid_reply_t){0};
    if (!cmd || (cmd->op!=EMU_MOUSE_OP_ACTIVATE && cmd->op!=EMU_MOUSE_OP_REPORT))
        return false;
    emu_mouse_reply_t wire;
    /* Codec validates complete input shape before any reply, even for A errors. */
    if (!(cmd->op==EMU_MOUSE_OP_ACTIVATE ? emu_mouse_reply_active(cmd,&wire)
        : emu_mouse_reply_ack(cmd,EMU_MOUSE_ACK_LOGICAL_ONLY,&wire))) return false;
    if (call!=EMU_HID_CALL_COMPLETED) {
        emu_mouse_error_t e;
        switch(call) {
        case EMU_HID_CALL_INVALID: e=EMU_MOUSE_ERROR_INVALID;break;
        case EMU_HID_CALL_NOT_READY: e=EMU_MOUSE_ERROR_DISABLED;break;
        case EMU_HID_CALL_BUSY: e=EMU_MOUSE_ERROR_INTERNAL;break;
        default: e=EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN;break;
        }
        return extension_error(reply,cmd,e);
    }
    if (!response || !same_mouse_command(cmd,&response->command))
        return extension_error(reply,cmd,EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN);
    if (response->result.status!=EMU_COMBINED_OK)
        return extension_error(reply,cmd,combined_error(response->result.status));
    if (!(response->epoch&1u) || response->result.hid_result!=EMU_HID_OK || response->result.session!=0)
        return extension_error(reply,cmd,EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN);
    if (cmd->op==EMU_MOUSE_OP_ACTIVATE) {
        if (response->result.effect!=EMU_MOUSE_LOGICAL_ONLY)
            return extension_error(reply,cmd,EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN);
        return emu_mouse_reply_active(cmd,&wire) && reply_text(reply,wire.text);
    }
    emu_mouse_ack_t effect;
    switch(response->result.effect) {
    case EMU_MOUSE_LOGICAL_ONLY: effect=EMU_MOUSE_ACK_LOGICAL_ONLY;break;
    case EMU_MOUSE_CALLBACK_RETURNED_UNCONFIRMED: effect=EMU_MOUSE_ACK_CALLBACK_RETURNED_UNCONFIRMED;break;
    default: return extension_error(reply,cmd,EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN);
    }
    return emu_mouse_reply_ack(cmd,effect,&wire) && reply_text(reply,wire.text);
}

static emu_hid_call_result_t forward_v1(void *context,
    const emu_hid_request_t *request, emu_hid_response_t *response, uint64_t timeout)
{
    return emu_hid_requester_call(context,request,response,timeout);
}

bool emu_hid_dispatch_combined(const emu_hid_combined_dispatch_t *d,
    const char *line, size_t length, emu_hid_reply_t *reply)
{
    if (!reply) return false;
    *reply=(emu_hid_reply_t){0};
    if (!d) return false;
    emu_hid_dispatch_t v1={d->managed,d->boot_id,
        d->requester?forward_v1:NULL,d->requester};
    emu_mouse_command_t cmd;
    emu_mouse_parse_result_t parsed=emu_mouse_protocol_parse(line,length,&cmd);
    if (parsed==EMU_MOUSE_PARSE_NOT_EXTENSION || !line || !length)
        return emu_hid_dispatch(&v1,line,length,reply);
    if (parsed!=EMU_MOUSE_PARSE_OK) return reply_text(reply,"EMUHID ERROR INVALID\n");
    bool qualified=d->mouse_qualified && d->managed && d->boot_id && d->requester &&
        atomic_load_explicit(&d->requester->ready,memory_order_acquire) &&
        d->requester->adapter && d->requester->adapter->mouse_session &&
        /* Both fields are immutable after unpublished binding. */
        d->requester->adapter->mouse_session->qualified &&
        d->requester->adapter->mouse_session->boot_id==d->boot_id;
    emu_mouse_reply_t wire;
    if (cmd.op==EMU_MOUSE_OP_PROBE)
        return emu_mouse_reply_probe(qualified,&wire) && reply_text(reply,wire.text);
    if (!qualified) return extension_error(reply,&cmd,EMU_MOUSE_ERROR_DISABLED);
    if (cmd.boot_id!=d->boot_id)
        return extension_error(reply,&cmd,EMU_MOUSE_ERROR_STALE_SESSION);
    emu_hid_mouse_response_t response={
        .result={.status=EMU_COMBINED_INVALID,.hid_result=EMU_HID_INVALID}};
    emu_hid_call_result_t call=emu_hid_requester_call_mouse(d->requester,&cmd,&response,EMU_HID_REQUEST_TIMEOUT_US);
    return emu_hid_mouse_dispatch_reply(&cmd,call,&response,reply);
}
