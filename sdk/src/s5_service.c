/* Luminol ABI v3 Modular Service Registry (s5_service.c) */
#include "s5_service_abi.h"
#include "s5_plugin_abi.h"
#include "s5_sdk.h"

_Static_assert(S5_PLUGIN_MAX_COUNT <= 32u, "consumer_mask bitfield requires <= 32 plugin slots");

typedef struct {
    uint8_t     used;
    int8_t      owner_slot;    /* -1 = Core, 0..S5_PLUGIN_MAX_COUNT-1 = plugin */
    uint16_t    core_pin_cnt;  /* Active Core calls pinning a plugin-owned service */
    uint32_t    fourcc;
    uint32_t    version;
    const void *vtable;
    uint32_t    consumer_mask; /* Bitmask of other live plugins that queried this plugin-owned service */
} S5ServiceEntry;

static S5ServiceEntry s_svcs[S5_SVC_MAX_COUNT];
static S5TaskMutex    s_svc_lock = S5_TASK_MUTEX_INIT;
static int32_t        s_svc_loading_owner = -1;

/* PC-first caller/owner resolution: prevents runtime plugin registrations from
 * escaping ownership AND prevents runtime plugins from unregistering Core/peer services. */
static int8_t svc_resolve_actor(uintptr_t caller_pc, const void *addr_hint) {
    if (addr_hint) {
        int32_t by_hint = s5_plugin_find_owner_by_pc((uintptr_t)addr_hint & ~(uintptr_t)1u);
        if (by_hint >= 0) return (int8_t)by_hint;
    }
    if (caller_pc != 0u) {
        int32_t by_pc = s5_plugin_find_owner_by_pc(caller_pc & ~(uintptr_t)1u);
        if (by_pc >= 0) return (int8_t)by_pc;
#ifndef S5_HOST_TEST
        return (int8_t)-1;
#endif
    }
    return (int8_t)s_svc_loading_owner;
}

void s5_service_init(void) {
    s5_mutex_init(&s_svc_lock);
    s_svc_loading_owner = -1;
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        s_svcs[i].used          = 0u;
        s_svcs[i].owner_slot    = -1;
        s_svcs[i].core_pin_cnt  = 0u;
        s_svcs[i].fourcc        = 0u;
        s_svcs[i].version       = 0u;
        s_svcs[i].vtable        = 0;
        s_svcs[i].consumer_mask = 0u;
    }
}

void s5_service_shutdown(void) {
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        s_svcs[i].used          = 0u;
        s_svcs[i].core_pin_cnt  = 0u;
        s_svcs[i].vtable        = 0;
        s_svcs[i].consumer_mask = 0u;
    }
    s5_mutex_unlock(&s_svc_lock);
}

void s5_service_shutdown_poweroff(void) {
    int got_lock = s5_mutex_trylock_bounded(&s_svc_lock, 1024u);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        s_svcs[i].used          = 0u;
        s_svcs[i].core_pin_cnt  = 0u;
        s_svcs[i].vtable        = 0;
        s_svcs[i].consumer_mask = 0u;
    }
    if (got_lock)
        s5_mutex_unlock(&s_svc_lock);
}

void s5_service_set_loading_owner(int32_t owner_slot) {
    s5_mutex_lock(&s_svc_lock);
    s_svc_loading_owner = owner_slot;
    s5_mutex_unlock(&s_svc_lock);
}

uint32_t s5_service_has_consumers(int32_t owner_slot) {
    if (owner_slot < 0 || (uint32_t)owner_slot >= S5_PLUGIN_MAX_COUNT)
        return 0u;
    uint32_t self_bit = 1u << (uint32_t)owner_slot;
    uint32_t mask = 0u;
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && (int32_t)s_svcs[i].owner_slot == owner_slot)
            mask |= (s_svcs[i].consumer_mask & ~self_bit);
    }
    s5_mutex_unlock(&s_svc_lock);
    return mask;
}

void s5_service_release_consumer(int32_t consumer_slot) {
    if (consumer_slot < 0 || (uint32_t)consumer_slot >= S5_PLUGIN_MAX_COUNT)
        return;
    uint32_t bit = 1u << (uint32_t)consumer_slot;
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used)
            s_svcs[i].consumer_mask &= ~bit;
    }
    s5_mutex_unlock(&s_svc_lock);
}

int s5_service_try_release_owner(int32_t owner_slot) {
    if (owner_slot < 0 || (uint32_t)owner_slot >= S5_PLUGIN_MAX_COUNT)
        return S5_OK;
    uint32_t self_bit = 1u << (uint32_t)owner_slot;
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && (int32_t)s_svcs[i].owner_slot == owner_slot &&
            ((s_svcs[i].consumer_mask & ~self_bit) != 0u || s_svcs[i].core_pin_cnt != 0u)) {
            s5_mutex_unlock(&s_svc_lock);
            return S5_ERR_BUSY;
        }
    }
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && (int32_t)s_svcs[i].owner_slot == owner_slot) {
            s_svcs[i].used          = 0u;
            s_svcs[i].vtable        = 0;
            s_svcs[i].consumer_mask = 0u;
        }
    }
    s5_mutex_unlock(&s_svc_lock);
    return S5_OK;
}

uint32_t s5_service_release_owner(int32_t owner_slot) {
    if (owner_slot < 0) return 0u;
    uint32_t removed = 0u;
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && (int32_t)s_svcs[i].owner_slot == owner_slot) {
            s_svcs[i].used          = 0u;
            s_svcs[i].vtable        = 0;
            s_svcs[i].consumer_mask = 0u;
            removed++;
        }
    }
    s5_mutex_unlock(&s_svc_lock);
    return removed;
}

int s5_service_register(uint32_t fourcc, uint32_t version, const void *vtable) {
    if (fourcc == 0u || version == 0u || !vtable)
        return S5_ERR_INVAL;
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    int8_t owner = svc_resolve_actor(caller_pc, vtable);
    s5_mutex_lock(&s_svc_lock);
    int32_t free_idx = -1;
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && s_svcs[i].fourcc == fourcc) {
            s5_mutex_unlock(&s_svc_lock);
            return S5_ERR_BUSY; /* Duplicate FourCC registration rejected */
        }
        if (!s_svcs[i].used && free_idx < 0)
            free_idx = (int32_t)i;
    }
    if (free_idx < 0) {
        s5_mutex_unlock(&s_svc_lock);
        return S5_ERR_BUSY;
    }
    s_svcs[free_idx].used          = 1u;
    s_svcs[free_idx].owner_slot    = owner;
    s_svcs[free_idx].core_pin_cnt  = 0u;
    s_svcs[free_idx].fourcc        = fourcc;
    s_svcs[free_idx].version       = version;
    s_svcs[free_idx].vtable        = vtable;
    s_svcs[free_idx].consumer_mask = 0u;
    s5_mutex_unlock(&s_svc_lock);
    return S5_OK;
}

int s5_service_unregister(uint32_t fourcc) {
    if (fourcc == 0u) return S5_ERR_INVAL;
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    int8_t caller = svc_resolve_actor(caller_pc, 0);
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && s_svcs[i].fourcc == fourcc) {
            /* Strict ownership enforcement: a plugin may ONLY unregister its own service,
             * never Core (-1) services or another plugin's service! */
            if (caller >= 0 && s_svcs[i].owner_slot != caller) {
                s5_mutex_unlock(&s_svc_lock);
                return S5_ERR_INVAL;
            }
            if (s_svcs[i].owner_slot >= 0) {
                uint32_t self_bit = 1u << (uint32_t)s_svcs[i].owner_slot;
                if ((s_svcs[i].consumer_mask & ~self_bit) != 0u || s_svcs[i].core_pin_cnt != 0u) {
                    s5_mutex_unlock(&s_svc_lock);
                    return S5_ERR_BUSY;
                }
            }
            s_svcs[i].used          = 0u;
            s_svcs[i].vtable        = 0;
            s_svcs[i].consumer_mask = 0u;
            s5_mutex_unlock(&s_svc_lock);
            return S5_OK;
        }
    }
    s5_mutex_unlock(&s_svc_lock);
    return S5_ERR_INVAL;
}

const void *s5_service_query(uint32_t fourcc, uint32_t min_version) {
    if (fourcc == 0u) return 0;
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    int8_t caller = svc_resolve_actor(caller_pc, 0);
    s5_mutex_lock(&s_svc_lock);
    const void *res = 0;
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && s_svcs[i].fourcc == fourcc && s_svcs[i].version >= min_version) {
            if (s_svcs[i].owner_slot >= 0 && caller >= 0 &&
                caller != s_svcs[i].owner_slot && (uint32_t)caller < S5_PLUGIN_MAX_COUNT) {
                s_svcs[i].consumer_mask |= (1u << (uint32_t)caller);
            }
            res = s_svcs[i].vtable;
            break;
        }
    }
    s5_mutex_unlock(&s_svc_lock);
    return res;
}

const void *s5_service_acquire(uint32_t fourcc, uint32_t min_version) {
    if (fourcc == 0u) return 0;
    s5_mutex_lock(&s_svc_lock);
    const void *res = 0;
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && s_svcs[i].fourcc == fourcc && s_svcs[i].version >= min_version) {
            if (s_svcs[i].core_pin_cnt < 0xFFFFu) {
                s_svcs[i].core_pin_cnt++;
                res = s_svcs[i].vtable;
            }
            break;
        }
    }
    s5_mutex_unlock(&s_svc_lock);
    return res;
}

void s5_service_release(uint32_t fourcc) {
    if (fourcc == 0u) return;
    s5_mutex_lock(&s_svc_lock);
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used && s_svcs[i].fourcc == fourcc) {
            if (s_svcs[i].core_pin_cnt > 0u)
                s_svcs[i].core_pin_cnt--;
            break;
        }
    }
    s5_mutex_unlock(&s_svc_lock);
}

uint32_t s5_service_count(void) {
    s5_mutex_lock(&s_svc_lock);
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < S5_SVC_MAX_COUNT; ++i) {
        if (s_svcs[i].used) cnt++;
    }
    s5_mutex_unlock(&s_svc_lock);
    return cnt;
}
