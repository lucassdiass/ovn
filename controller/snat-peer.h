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

#ifndef OVN_SNAT_PEER_H
#define OVN_SNAT_PEER_H 1

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <netinet/in.h>

/* SNAT port range partitioning between the nodes of a replicated gateway.
 *
 * All the nodes of a replicated gateway share a single chassis name, and
 * therefore the same logical flows, but every node translates stateful SNAT
 * to its own block of source ports ("ovn-snat-port-range").  A reply may be
 * delivered by the physical network to any node, and its destination port
 * identifies the node that holds the conntrack entry of the connection.
 * Every node therefore forwards the replies whose destination port belongs
 * to another node's block ("ovn-snat-peers") to that node, through a
 * dedicated Geneve tunnel between the nodes' own, unique, IP addresses
 * ("ovn-snat-peer-encap-ip"), and the receiving node processes them as if
 * they had been received on its own localnet port. */

/* external_ids key that marks the OVS tunnel port used between peers. */
#define SNAT_PEER_TUNNEL_EXT_ID "ovn-snat-peer-tunnel"

/* Default UDP destination port of the Geneve tunnel between peers.  It must
 * differ from the one of the regular OVN tunnels, so that the packets
 * received from a peer are told apart by their OpenFlow in_port. */
#define SNAT_PEER_DEFAULT_DST_PORT 6082

struct ovsrec_open_vswitch_table;

struct snat_peer {
    char *ip;                   /* Unique IP address of the peer node. */
    struct in6_addr addr;       /* 'ip', parsed (IPv4-mapped for IPv4). */
    uint16_t port_min;          /* SNAT source port block of the peer. */
    uint16_t port_max;
};

struct snat_peer_config {
    char *local_ip;             /* "ovn-snat-peer-encap-ip", NULL if unset. */
    uint16_t dst_port;          /* "ovn-snat-peer-dst-port". */
    struct snat_peer *peers;    /* "ovn-snat-peers". */
    size_t n_peers;
};

bool snat_port_range_parse(const char *s, uint16_t *min, uint16_t *max);
void snat_port_range_get(const struct ovsrec_open_vswitch_table *,
                         const char *chassis_id,
                         uint16_t *min, uint16_t *max);

void snat_peer_config_init(struct snat_peer_config *);
void snat_peer_config_read(struct snat_peer_config *,
                           const struct ovsrec_open_vswitch_table *,
                           const char *chassis_id);
void snat_peer_config_destroy(struct snat_peer_config *);

static inline bool
snat_peer_config_is_enabled(const struct snat_peer_config *cfg)
{
    return cfg->local_ip && cfg->n_peers;
}

#endif /* controller/snat-peer.h */
