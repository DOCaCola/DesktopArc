// SPDX-License-Identifier: MPL-2.0
#include "agent.h"
#include <stdio.h>
#include <string.h>

// The ICE engine is driven without a socket thread. A remote endpoint discovered
// by an incoming check must keep both its direct and relayed check entries.
#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

#define CREDENTIALS "a=ice-ufrag:peer\r\na=ice-pwd:abcdefghijklmnopqrstuv\r\n"
#define HOST "a=candidate:signaled 1 UDP 2100000000 127.0.0.1 41001 typ host"
#define OTHER "a=candidate:other 1 UDP 2000000000 127.0.0.1 41002 typ host"

static int exercise(juice_agent_t *a, agent_mode_t mode, bool trickle, bool relay) {
    a->mode = mode;
    if (trickle)
        REQUIRE(juice_set_remote_description(a, CREDENTIALS) == 0);

    // One allocation, with its own local base, in addition to the direct socket.
    ice_candidate_t local, remote;
    REQUIRE(ice_parse_candidate_sdp("a=candidate:turn 1 UDP 1000 127.0.0.1 41003 typ relay", &local) == 0);
    agent_stun_entry_t *allocation = &a->entries[a->entries_count++];
    allocation->type = AGENT_STUN_ENTRY_TYPE_RELAY;
    allocation->relayed = local.resolved;
    REQUIRE(agent_add_local_relayed_candidate(a, &local.resolved) == 0);
    REQUIRE(ice_parse_candidate_sdp(HOST, &remote) == 0);
    REQUIRE(agent_add_remote_reflexive_candidate(a, ICE_CANDIDATE_TYPE_PEER_REFLEXIVE,
                                                1800000000, &remote.resolved) == 0);
    REQUIRE(a->candidate_pairs_count == 2 && a->entries_count == 3);
    REQUIRE(a->entries[2].relay_entry == allocation);

    // A trickle can arrive after nomination, even with a consent probe outstanding.
    // In a complete description the early incoming check precedes the credentials.
    agent_stun_entry_t *active = &a->entries[relay ? 2 : 1];
    if (trickle) {
        a->selected_pair = active->pair;
        atomic_store(&a->selected_entry, active);
        active->pair->state = ICE_CANDIDATE_PAIR_STATE_SUCCEEDED;
        active->pair->nominated = true;
        active->pair->consent_expiry = 12345;
        active->state = AGENT_STUN_ENTRY_STATE_SUCCEEDED_KEEPALIVE;
        active->consent[0].expires = 9876;
        memcpy(active->consent[0].id, active->transaction_id, STUN_TRANSACTION_ID_SIZE);
        REQUIRE(juice_add_remote_candidate(a, OTHER) == 0);
        REQUIRE(a->ordered_pairs[0]->remote->priority == 2000000000);
        REQUIRE(juice_add_remote_candidate(a, HOST) == 0);
    } else {
        REQUIRE(juice_set_remote_description(a, CREDENTIALS OTHER "\r\n" HOST "\r\n") == 0);
    }

    REQUIRE(a->remote.candidates_count == 2);
    REQUIRE(a->candidate_pairs_count == 4 && a->entries_count == 5);
    REQUIRE(a->ordered_pairs[0] == &a->candidate_pairs[0]);
    for (int i = 0; i < 2; ++i) {
        ice_candidate_pair_t *p = &a->candidate_pairs[i];
        REQUIRE(p == a->entries[i + 1].pair);
        REQUIRE(p->remote == &a->remote.candidates[0]);
        REQUIRE(p->remote->type == ICE_CANDIDATE_TYPE_HOST);
        REQUIRE(strcmp(p->remote->foundation, "signaled") == 0);
        REQUIRE(p->remote->priority == remote.priority);
        ice_candidate_pair_t expected = *p;
        REQUIRE(ice_update_candidate_pair(&expected, mode == AGENT_MODE_CONTROLLING) == 0);
        REQUIRE(p->priority == expected.priority);
    }
    if (trickle) {
        REQUIRE(a->selected_pair == active->pair && atomic_load(&a->selected_entry) == active);
        REQUIRE(active->pair->state == ICE_CANDIDATE_PAIR_STATE_SUCCEEDED);
        REQUIRE(active->pair->nominated && active->pair->consent_expiry == 12345);
        REQUIRE(active->state == AGENT_STUN_ENTRY_STATE_SUCCEEDED_KEEPALIVE);
        REQUIRE(active->consent[0].expires == 9876 && !active->transaction_id_expired);
        REQUIRE(memcmp(active->consent[0].id, active->transaction_id, STUN_TRANSACTION_ID_SIZE) == 0);
    }
    return 0;
}

int main(void) {
    const agent_mode_t roles[] = {AGENT_MODE_CONTROLLING, AGENT_MODE_CONTROLLED};
    int failures = 0;
    for (int i = 0; i < 2; ++i) {
        for (int scene = 0; scene < 3; ++scene) {
            juice_config_t config = {0};
            juice_agent_t *a = juice_create(&config);
            REQUIRE(a);
            if (exercise(a, roles[i], scene != 0, scene == 2)) {
                fprintf(stderr, "role %d, scene %d failed\n", roles[i], scene);
                ++failures;
            }
            juice_destroy(a);
        }
    }
    return failures != 0;
}
