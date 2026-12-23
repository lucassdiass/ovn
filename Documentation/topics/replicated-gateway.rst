..
      Licensed under the Apache License, Version 2.0 (the "License"); you may
      not use this file except in compliance with the License. You may obtain
      a copy of the License at

          http://www.apache.org/licenses/LICENSE-2.0

      Unless required by applicable law or agreed to in writing, software
      distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
      WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
      License for the specific language governing permissions and limitations
      under the License.

      Convention for heading levels in OVN documentation:

      =======  Heading 0 (reserved for the title in a document)
      -------  Heading 1
      ~~~~~~~  Heading 2
      +++++++  Heading 3
      '''''''  Heading 4

      Avoid deeper levels because they do not render well.

==================
Replicated Gateway
==================

A *replicated gateway* is a group of two or more physical nodes that present
themselves to OVN as a single chassis. Every node of the group runs its own
``ovn-controller``, but all of them are configured with the same chassis name
(``external_ids:system-id``) and with the same encapsulation IP
(``external_ids:ovn-encap-ip``). The encapsulation IP is an anycast address,
it is announced into the underlay (statically or by a routing protocol) by all
the nodes of the group, and the underlay load-balances the tunnel traffic
between them with ECMP.

::

                        underlay with ECMP to 10.0.0.1

    +-------------------+                       +----------------------+
    |                   |  nexthop via gw-1     |  gateway node 1      |
    |   hypervisor      +---------------------->|  system-id: vgw      |
    |                   |                       |  ovn-encap-ip:       |
    |   ovn-encap-ip:   |                       |          10.0.0.1    |
    |     192.168.0.10  |                       +----------+-----------+
    |                   |                                  |
    |                   |  nexthop via gw-2     +----------+-----------+
    |                   +---------------------->|  gateway node 2      |
    |                   |                       |  system-id: vgw      |
    +-------------------+                       |  ovn-encap-ip:       |
                                                |          10.0.0.1    |
                                                +----------+-----------+
                                                           |
                                       physical network    |
    -------------------------------------------------------+------------

From the point of view of the OVN databases there is a single chassis: a single
``Chassis`` record, a single ``Encap`` record, and a single binding for every
port that is placed on the replicated gateway (for example the chassisredirect
port of a distributed gateway port). ``ovn-northd`` and the other
``ovn-controller`` instances do not know, and do not need to know, how many
physical nodes are behind that chassis. A hypervisor keeps a single tunnel to
the anycast encapsulation IP, and the underlay decides which node of the group
terminates a given flow.

There is no coordination and no leader election between the nodes of the
group while writing to SBDB: every ``ovn-controller`` independently does the
full bookkeeping for that one chassis, and it is the idempotence of those
writes that keeps them from fighting each other.

Two consequences follow from this.  First, the columns that OVN derives from
the local node rather than from the configuration must be forced to the same
value on every node.  More detailed information on this is provided in the
``Identical OVS and OVN configuration and features`` section below.  Second,
the nodes do not share any runtime state, so nothing that relies on conntrack
can be used on a replicated gateway, see the
``Only stateless traffic is supported`` section below.

Use case
--------
This is useful when the capacity or the availability of a single gateway node
is not enough: the group scales horizontally, and losing one node only means
that the underlay stops using one of the ECMP nexthops, without any change in
the OVN databases and without the gateway having to be rescheduled to another
chassis.

A typical deployment looks as follows:

* Two (or more) gateway nodes are installed with the same OVN and OVS
  versions and with an identical ``ovn-controller`` configuration. Each of
  them configures the anycast encapsulation IP locally, e.g. on the loopback
  interface, so that the kernel accepts the tunnel packets destined to it::

      $ ovs-vsctl set open . external-ids:system-id=vgw
      $ ovs-vsctl set open . external-ids:ovn-encap-ip=10.0.0.1
      $ ovs-vsctl set open . external-ids:ovn-encap-type=geneve
      $ ip address add 10.0.0.1/32 dev lo

* The anycast address is reachable in the underlay through the physical
  addresses of all the nodes of the group. On the hypervisors, and on any
  other node that has to reach the replicated gateway, this is an ECMP route::

      $ ip route replace 10.0.0.1/32 \
            nexthop via 192.168.0.1 dev eth0 \
            nexthop via 192.168.0.2 dev eth0

  In a real deployment the route is normally learned from the fabric, with the
  gateway nodes advertising the anycast ip.

* The logical topology is configured as usual, referring to the chassis by its
  single name, e.g.::

      $ ovn-nbctl lrp-set-gateway-chassis lr0-public vgw 10

Requirements and restrictions
-----------------------------

The nodes of a replicated gateway are not independent chassis, they are one
chassis that happens to run on several machines. Everything that OVN stores
per chassis is therefore shared, and everything that OVN computes per chassis
must produce the same result on every node of the group. This leads to the
following requirements.

Identical OVS and OVN configuration and features
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

All the nodes of the group must run the same OVS and OVN versions and must
expose the same set of features. ``ovn-controller`` reports the capabilities
of the local OVS instance in the ``Chassis`` record (``other_config``, for
example the supported datapath interface types, and the various
``ovn-chassis-feature`` entries), and ``ovn-northd`` generates the logical
flows for the chassis based on those values. If the nodes disagree, the
``Chassis`` record will keep flapping between the values reported by each node,
``ovn-northd`` will keep recomputing, and the node whose capabilities do not
match the ones currently published may not be able to process the flows it
receives.

For the same reason, every chassis scoped configuration option has to be
identical on all the nodes, including, for example: ``external_ids:hostname``,
``external_ids:ovn-bridge-mappings`` and all others.

Only stateless traffic is supported
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The nodes of a replicated gateway do not share any runtime state, and in
particular they do not share conntrack. The underlay picks one of them per
flow, and nothing guarantees that the two directions of a connection, or the
packets of a connection before and after a change of the ECMP nexthops (a node
being added, removed, rebooted or simply an ECMP rehash), are handled by the
same node. Any feature that needs the connection state to be on the node that
processes the packet is therefore not supported on a replicated gateway:

* load balancers,
* stateful NAT, that is ``snat`` and ``dnat_and_snat`` (unless configured as
  stateless, or, for ``snat``, with a different external IP per node as
  described in ``Stateful SNAT with a per-node external IP`` below), and NAT
  with ``ct-commit-all`` enabled,
* stateful ACLs, and anything else that relies on conntrack, for example
  load balancer hairpinning or ECMP routes with
  ``options:ecmp_symmetric_reply`` set.

Only stateless forwarding, e.g. plain routing and switching, stateless NAT and
stateless ACLs, behaves correctly, because every packet can be handled
independently by any node of the group.

Stateful SNAT with a per-node external IP
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Many logical IPs behind a single external IP (N:1 ``snat``) cannot be
stateless: without connection state there is no way to know which logical IP
a reply belongs to.  It can still be used on a replicated gateway if every
node uses its own external IP, so that replies are always routed back to the
node that holds the conntrack entry of the connection:

* The ``snat`` rule uses a template variable as external IP::

      $ ovn-nbctl lr-nat-add lr0 snat ^SNAT_IP 10.0.0.0/24

* Every node defines its own value locally.  Local template variables take
  precedence over ``Chassis_Template_Var``, which is shared by all the nodes
  since they use the same chassis name::

      # gateway node 1
      $ ovs-vsctl set open . \
            external-ids:ovn-local-template-var-SNAT_IP=172.16.1.11
      # gateway node 2
      $ ovs-vsctl set open . \
            external-ids:ovn-local-template-var-SNAT_IP=172.16.1.12

* Every node announces only its own external IP to the physical network,
  e.g., as a /32 route via BGP from a routing daemon configured on that
  node.  OVN does not build ARP responder flows for template external IPs and
  does not advertise them with dynamic routing.

The traffic of a connection leaving the replicated gateway always goes
through the same node, as long as the underlay hashes it consistently: the
source port of the tunnel is derived from a hash of the inner packet.  The
replies are routed to that node because its external IP is only announced by
it.

When a node fails, only the connections that were translated by that node are
lost; new connections are immediately handled by the remaining nodes, without
any failover in the OVN databases.  The underlay must use resilient ECMP
hashing, otherwise a change in the set of nodes moves connections of the
surviving nodes to a node that has no state for them, and with a different
external IP.

Stateful SNAT with a shared external IP
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

All the nodes can also share a single SNAT external IP, keeping a plain
``snat`` rule in the Northbound database, if every node translates to its own
block of source ports.  The destination port of a reply then identifies the
node that holds the conntrack entry of its connection:

* The ``snat`` rule is the usual one::

      $ ovn-nbctl lr-nat-add lr0 snat 172.16.1.200 10.0.0.0/24

* Every node uses a different, non-overlapping source port range for SNAT
  rules that have no ``external_port_range``::

      # gateway node 1
      $ ovs-vsctl set open . external-ids:ovn-snat-port-range=4096-8191
      # gateway node 2
      $ ovs-vsctl set open . external-ids:ovn-snat-port-range=8192-12287

* The physical network may deliver a reply to any node.  Every node therefore
  knows the unique IP address and the port range of the other nodes, its
  *peers*, and its own unique IP address, which is used as source of a Geneve
  tunnel between the nodes, separate from the tunnels to the anycast
  encapsulation IP::

      # gateway node 1
      $ ovs-vsctl set open . \
            external-ids:ovn-snat-peer-encap-ip=192.168.0.1 \
            external-ids:ovn-snat-peers="192.168.0.2:8192-12287"
      # gateway node 2
      $ ovs-vsctl set open . \
            external-ids:ovn-snat-peer-encap-ip=192.168.0.2 \
            external-ids:ovn-snat-peers="192.168.0.1:4096-8191"

  ``ovn-controller`` then creates the tunnel port, with UDP destination port
  6082 by default (``external-ids:ovn-snat-peer-dst-port``), and every
  unicast, non-fragmented TCP or UDP packet received on a localnet port
  whose destination port belongs to the range of a peer is sent to that
  peer, which processes it as if it had been received on its own localnet
  port.  A packet received from a peer is never forwarded again.  Aligned
  power of two ranges need a single flow per peer, protocol and address
  family; other ranges are split into several aligned blocks.

* When the external network is reached through L2 EVPN instead of a localnet
  port (``dynamic-routing-vni`` on the logical switch), all the nodes use the
  same anycast VTEP address (``external-ids:ovn-evpn-local-ip``) and the
  replies come back over VXLAN.  The packets received from a remote VTEP are
  forwarded in the same way, with the VNI as tunnel key and the address of
  the remote VTEP in a Geneve option of their own, because the logical input
  port of a remote VTEP is allocated by every node on its own.  The peer
  processes them as if it had received them from that remote VTEP.  A
  forwarded packet carries 50 bytes of Geneve headers plus 8 bytes for the
  OVN option or 20 bytes for the VTEP option, which the MTU of the network
  between the nodes must allow for.

The traffic of a connection must keep going through the same node, which the
underlay ensures by hashing the outer headers of the tunnel packets, as in
the previous section.  The following is not covered:

* protocols without ports, such as ICMP, which are not partitioned, and whose
  replies are processed by the node that receives them,
* IP fragments, which are processed by the node that receives them,
* the source port range applies to every stateful SNAT of the node to an IP
  address without a port range of its own, including ``dnat_and_snat`` rules
  and load balancer and router force SNAT.

Example
-------

The ``ovn multinode replicated gateway`` test in ``tests/multinode.at`` sets up
a complete example of a two node replicated gateway with an underlay ECMP route
to the anycast encapsulation IP, a hypervisor with a VM behind the gateway
and an external node that does not run OVN at all.
