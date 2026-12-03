/* Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at:
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <config.h>

#include "snat-peer.h"

/* OVS includes. */
#include "lib/vswitch-idl.h"
#include "openvswitch/vlog.h"
#include "util.h"

/* OVN includes. */
#include "lib/ovn-util.h"

VLOG_DEFINE_THIS_MODULE(snat_peer);

/* Parses a "MIN-MAX" port range, with 1 <= MIN <= MAX <= 65535. */
bool
snat_port_range_parse(const char *s, uint16_t *min, uint16_t *max)
{
    unsigned int lo, hi;
    int n = 0;

    if (!ovs_scan(s, "%u-%u%n", &lo, &hi, &n) || s[n]
        || !lo || lo > hi || hi > UINT16_MAX) {
        return false;
    }
    *min = lo;
    *max = hi;
    return true;
}

/* Reads "external_ids:ovn-snat-port-range=MIN-MAX", the source port range
 * for stateful SNAT rules that have no port range of their own.  Sets both
 * '*min' and '*max' to 0 if it is not set or not valid. */
void
snat_port_range_get(const struct ovsrec_open_vswitch_table *ovs_table,
                    const char *chassis_id, uint16_t *min, uint16_t *max)
{
    const struct ovsrec_open_vswitch *cfg =
        ovsrec_open_vswitch_table_first(ovs_table);
    const char *range = cfg && chassis_id
        ? get_chassis_external_id_value(&cfg->external_ids, chassis_id,
                                        "ovn-snat-port-range", NULL)
        : NULL;

    *min = *max = 0;
    if (!range || !range[0]) {
        return;
    }
    if (!snat_port_range_parse(range, min, max)) {
        static struct vlog_rate_limit rl = VLOG_RATE_LIMIT_INIT(1, 5);
        VLOG_WARN_RL(&rl, "Invalid ovn-snat-port-range \"%s\", expected "
                     "MIN-MAX with 1 <= MIN <= MAX <= 65535; ignoring it.",
                     range);
        *min = *max = 0;
    }
}

void
snat_peer_config_init(struct snat_peer_config *cfg)
{
    *cfg = (struct snat_peer_config) {
        .dst_port = SNAT_PEER_DEFAULT_DST_PORT,
    };
}

void
snat_peer_config_destroy(struct snat_peer_config *cfg)
{
    for (size_t i = 0; i < cfg->n_peers; i++) {
        free(cfg->peers[i].ip);
    }
    free(cfg->peers);
    free(cfg->local_ip);
    snat_peer_config_init(cfg);
}

/* Parses one "IP:MIN-MAX" entry of "ovn-snat-peers".  An IPv6 address may
 * be enclosed in brackets, e.g., "[fd00::2]:8192-12287". */
static bool
snat_peer_parse(const char *entry, struct snat_peer *peer)
{
    const char *colon = strrchr(entry, ':');
    if (!colon || colon == entry) {
        return false;
    }

    char *ip = xmemdup0(entry, colon - entry);
    size_t len = strlen(ip);
    if (len > 2 && ip[0] == '[' && ip[len - 1] == ']') {
        memmove(ip, ip + 1, len - 2);
        ip[len - 2] = '\0';
    }

    if (!ip46_parse(ip, &peer->addr)
        || !snat_port_range_parse(colon + 1, &peer->port_min,
                                  &peer->port_max)) {
        free(ip);
        return false;
    }
    peer->ip = ip;
    return true;
}

static bool
ranges_overlap(uint16_t min1, uint16_t max1, uint16_t min2, uint16_t max2)
{
    return min1 <= max2 && min2 <= max1;
}

/* Reads the SNAT peer configuration of this node from the OVS database:
 *
 *   - external_ids:ovn-snat-peer-encap-ip: the unique IP address of this
 *     node, used as source of the tunnel between peers.
 *
 *   - external_ids:ovn-snat-peers: "IP:MIN-MAX[,IP:MIN-MAX]...", the unique
 *     IP address and the SNAT source port block of every other node.
 *
 *   - external_ids:ovn-snat-peer-dst-port: the UDP destination port of the
 *     Geneve tunnel between peers, SNAT_PEER_DEFAULT_DST_PORT by default.
 *
 * Invalid entries are ignored with a warning, as are the peers whose address
 * family differs from the one of the local address. */
void
snat_peer_config_read(struct snat_peer_config *cfg,
                      const struct ovsrec_open_vswitch_table *ovs_table,
                      const char *chassis_id)
{
    snat_peer_config_destroy(cfg);

    const struct ovsrec_open_vswitch *ovs =
        ovsrec_open_vswitch_table_first(ovs_table);
    if (!ovs || !chassis_id) {
        return;
    }

    const struct smap *ids = &ovs->external_ids;
    const char *peers = get_chassis_external_id_value(ids, chassis_id,
                                                      "ovn-snat-peers", NULL);
    const char *local_ip =
        get_chassis_external_id_value(ids, chassis_id,
                                      "ovn-snat-peer-encap-ip", NULL);
    if (!peers || !peers[0]) {
        return;
    }

    struct in6_addr local_addr;
    if (!local_ip || !ip46_parse(local_ip, &local_addr)) {
        static struct vlog_rate_limit rl = VLOG_RATE_LIMIT_INIT(1, 5);
        VLOG_WARN_RL(&rl, "ovn-snat-peers is set but ovn-snat-peer-encap-ip "
                     "\"%s\" is missing or invalid; not forwarding SNAT "
                     "replies to peers.", local_ip ? local_ip : "");
        return;
    }
    bool local_v4 = IN6_IS_ADDR_V4MAPPED(&local_addr);

    const char *dst_port =
        get_chassis_external_id_value(ids, chassis_id,
                                      "ovn-snat-peer-dst-port", NULL);
    if (dst_port) {
        unsigned short port;
        if (!ovn_str_to_ushort(dst_port, 10, &port) || !port) {
            static struct vlog_rate_limit rl = VLOG_RATE_LIMIT_INIT(1, 5);
            VLOG_WARN_RL(&rl, "Invalid ovn-snat-peer-dst-port \"%s\"; using "
                         "%d.", dst_port, SNAT_PEER_DEFAULT_DST_PORT);
        } else {
            cfg->dst_port = port;
        }
    }

    uint16_t local_min, local_max;
    snat_port_range_get(ovs_table, chassis_id, &local_min, &local_max);

    char *copy = xstrdup(peers);
    char *save_ptr = NULL;
    size_t allocated = 0;
    for (char *entry = strtok_r(copy, ", ", &save_ptr); entry;
         entry = strtok_r(NULL, ", ", &save_ptr)) {
        struct snat_peer peer;
        if (!snat_peer_parse(entry, &peer)) {
            static struct vlog_rate_limit rl = VLOG_RATE_LIMIT_INIT(1, 5);
            VLOG_WARN_RL(&rl, "Invalid ovn-snat-peers entry \"%s\", expected "
                         "IP:MIN-MAX; ignoring it.", entry);
            continue;
        }
        if (IN6_IS_ADDR_V4MAPPED(&peer.addr) != local_v4) {
            static struct vlog_rate_limit rl = VLOG_RATE_LIMIT_INIT(1, 5);
            VLOG_WARN_RL(&rl, "ovn-snat-peers entry \"%s\" has a different "
                         "address family than ovn-snat-peer-encap-ip; "
                         "ignoring it.", entry);
            free(peer.ip);
            continue;
        }
        if (local_min && ranges_overlap(peer.port_min, peer.port_max,
                                        local_min, local_max)) {
            static struct vlog_rate_limit rl = VLOG_RATE_LIMIT_INIT(1, 5);
            VLOG_WARN_RL(&rl, "ovn-snat-peers entry \"%s\" overlaps the local "
                         "ovn-snat-port-range; replies in the overlap are "
                         "forwarded to the peer.", entry);
        }
        if (cfg->n_peers == allocated) {
            cfg->peers = x2nrealloc(cfg->peers, &allocated,
                                    sizeof *cfg->peers);
        }
        cfg->peers[cfg->n_peers++] = peer;
    }
    free(copy);

    if (cfg->n_peers) {
        cfg->local_ip = xstrdup(local_ip);
    }
}
