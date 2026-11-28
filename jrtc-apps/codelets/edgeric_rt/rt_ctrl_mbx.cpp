// Copyright (c) Microsoft Corporation. Licensed under the MIT license.
//
// rt_ctrl_mbx - EdgeRIC-RT action intake on the slot-mailbox model (v2).
//
// HOOK: mac_sched_slot_ctrl (CONTROL; once per cell per slot, before DL scheduling).
//
// rt_ctrl (v1) keeps the muApp's actions in a ring indexed by TTI and decides HIT, HOLD or NONE itself. This codelet
// does neither: it is a slot actor. Each slot it drains up to RT_MAX_SUBMIT actions from rt_act_in and hands them to
// the gNB as actuations, each with
//   - target   = the action's RANtime (RT_TARGET_TTI): applied at the start of exactly that slot;
//   - validity = 1 + hold: in force from its slot for hold more slots (HOLD), unless a later action supersedes it.
// The gNB's slot mailbox queues them by target, applies them, and reports one outcome per action
// (mac_sched_slot_control_applied) plus the same status and counters as v1 in the slot report, so the bridge xApp and
// the muApps run unchanged. A malformed action is handed in with no UE, which the mailbox counts as invalid.
//
// Needs a gNB with the slot mailbox (jbpf_mac_sched_slot_ctrl_info of 928 bytes): on an older gNB the context is too
// short, the codelet does nothing, and the stock scheduler runs.

#include <linux/bpf.h>
#include <string.h>

#include "jbpf_srsran_contexts.h"
#include "rt_wire.h"

#include "../utils/misc_utils.h"

#define SEC(NAME) __attribute__((section(NAME), used))

#include "jbpf_defs.h"
#include "jbpf_helper.h"

jbpf_control_input_map(rt_act_in, rt_action_msg, 64);

// Receive buffer (keeps the 168-byte message off the 512-byte eBPF stack).
struct jbpf_load_map_def SEC("maps") rt_scratch = {
    .type        = JBPF_MAP_TYPE_ARRAY,
    .key_size    = sizeof(uint32_t),
    .value_size  = sizeof(struct rt_action_msg),
    .max_entries = 1,
};

static inline void rt_to_actuation(struct rt_actuation* a, const struct rt_action_msg* m)
{
    const int ok = m->magic == RT_ACTION_MAGIC && m->ver == RT_ACTION_VER && m->n <= RT_MAX_UES;

    a->target          = m->tti;
    a->t_src_report_ns = m->t_src_report_ns;
    a->t_sent_ns       = m->t_sent_ns;
    a->request_id      = m->seq;
    a->validity_slots  = 1 + m->hold;
    a->src_tti         = m->src_tti;
    a->flags           = m->flags;
    a->target_kind     = RT_TARGET_TTI;
    a->n               = ok ? (uint16_t)m->n : 0; // no UE: the mailbox rejects it as invalid
    a->kind            = RT_KIND_DL_UE_WEIGHTS;
#pragma unroll
    for (int i = 0; i < RT_MAX_UES; i++) {
        a->ue[i] = m->ue[i];
    }
}

extern "C" SEC("jbpf_srsran_generic")
uint64_t jbpf_main(void* state)
{
    struct jbpf_ran_generic_ctx* ctx = (jbpf_ran_generic_ctx*)state;

    struct rt_ctrl_ctx_v2* ci = (struct rt_ctrl_ctx_v2*)ctx->data;
    if (reinterpret_cast<uint8_t*>(ci) + sizeof(struct rt_ctrl_ctx_v2) > reinterpret_cast<uint8_t*>(ctx->data_end)) {
        return JBPF_CODELET_FAILURE; // a gNB without the slot mailbox
    }

    uint32_t              zero = 0;
    struct rt_action_msg* m    = (struct rt_action_msg*)jbpf_map_lookup_elem(&rt_scratch, &zero);
    if (!m) {
        return JBPF_CODELET_FAILURE;
    }

    ci->v1.status = RT_STATUS_NONE;
    ci->api       = RT_API_MAILBOX;
    uint32_t n    = 0;
#pragma unroll
    for (int i = 0; i < RT_MAX_SUBMIT; i++) {
        if (jbpf_control_input_receive(&rt_act_in, m, sizeof(struct rt_action_msg)) <= 0) {
            break;
        }
        rt_to_actuation(&ci->submit[i], m);
        n = i + 1;
    }
    ci->n_submit = n;
    return JBPF_CODELET_SUCCESS;
}
