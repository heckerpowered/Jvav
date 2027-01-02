# Virtual TCP and RFC 9293

This is a source map for the experimental in-process stack on macOS, Linux and Windows. It follows [RFC 9293, Appendix B, Table 8](https://www.rfc-editor.org/rfc/rfc9293.html#table-8) in order. The normative text in the body of the RFC takes precedence. Several IDs cover more than one case. The 126 entries below retain all 119 distinct IDs, including the separate IPv4 and IPv6 rows. A repeated ID does not represent another requirement.

**Implemented** identifies a code path. **Limited** names a boundary or a difference from the recommendation. **Conditional** marks a condition absent from this link model. **Omitted** identifies a discretionary feature without an implementation. **Caller** marks guidance for applications. A status is a source assessment. It does not mean the implementation passed a conformance suite or interoperation with another TCP stack.

The [public API](tcp.jvav) selects the host stack unless the caller requests a [virtual stack](stack.jvav). Kernel TCP behavior belongs to the host OS. On a virtual network, I/O and status requests drive the [link and its timers](ethernet/virtual_link.jvav). There is no wall-clock delivery guarantee while the application is idle.

## Packetization and PUSH

See [the local send queue](tcp/engine.jvav), [socket writes](tcp/socket.jvav) and [record submission](tcp/crypt_stream.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MAY-16 | Omitted | Plain TCP immediately packetizes each accepted prefix. There is no uncork operation. |
| SHLD-27 | Limited | Successive application writes can each carry PSH. Already emitted segments are never combined. |
| MAY-15 | Omitted | There is no application argument for PSH. |
| MUST-60 | Implemented | A positive write commits bytes to the transport. A blocked writer waits for window, recovery or pacing progress. |
| MUST-61 | Implemented | The sender marks the last data segment of a write with PSH. A tcpcrypt Init exchange also uses PSH. |
| MAY-17 | Omitted | Reads expose bytes, with no notification for the sender's PSH boundary. |
| SHLD-28 | Implemented | The write limit considers available data, effective MSS, congestion and flow-control credit and the selected path. |

## Advertised window and persistence

See [window scaling](tcp/flow.jvav), [sequence arithmetic](tcp/sequence.jvav) and the receive_window, acknowledge, persist and probe_window operations in [the connection](tcp/engine.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-1 | Implemented | Decode the wire field as uint16 before scaling. |
| REC-1 | Implemented | Compute the scaled window and byte distances in uint64, with signed serial-number comparisons. |
| SHLD-14 | Limited | Buffer resizing, a full record queue or rounding to a scaled window unit can move the right edge back. |
| SHLD-15 | Implemented | A full or overcommitted send window blocks fresh bytes except a persist probe. |
| SHLD-16 | Implemented | Previously transmitted bytes remain on the recovery queue after a reduction. |
| SHLD-17 | Limited | A responsive zero window without an explicit application timeout can persist. An ordinary nonzero window still uses the delivery timeout. |
| MUST-34 | Implemented | Check in-flight data against the new limit before subtracting it. Retain unacknowledged data. |
| MAY-8 | Implemented | A full receive buffer can advertise zero until the application reads. |
| MUST-35 | Implemented | Closing the window switches to a persist timer separate from congestion-loss processing. |
| MUST-36 | Implemented | Retry one unacknowledged byte, duplicate the previous byte or permit the first pending byte as a probe. |
| SHLD-29 | Implemented | Schedule the first probe one current retransmission interval after blocking. |
| SHLD-30 | Implemented | Double subsequent intervals up to 60 seconds. |
| MUST-37 | Implemented | A response renews persistence unless the application has selected a finite local deadline. |
| MAY-7 | Implemented | Old data remains eligible for retransmission even after the window moves across it. |
| MUST-66 | Implemented | Check resets first. At a closed window, process an urgent mark at RCV.NXT before rejecting payload. |

## Urgent indications

See [the urgent API](tcp.jvav), [connection-level mappings](tcp/multipath/data.jvav) and [protected urgent offsets](tcp/crypt_stream.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-30 | Implemented | The virtual stream supports sending and receiving an in-band urgent indication. |
| MUST-62 | Implemented | The TCP pointer identifies the byte immediately after the urgent prefix. Convert the inclusive tcpcrypt offset on input. |
| MUST-31 | Implemented | Each accepted prefix can advance the mark. Repeat a short write for the rest of a long urgent region. |
| MUST-32 | Implemented | An application can register a wait with `wait_urgent_async`. It can also observe an already pending mark. |
| MUST-33 | Implemented | `urgent_bytes` counts remaining application bytes up to the mark. |
| SHLD-13 | Caller | Ordinary writes do not request urgent handling. Prefer application framing for new protocols. |

## Options, MSS and checksum

See [TCP wire encoding](transport.jvav), [the option list and negotiation](tcp/options.jvav), [per-path limits](tcp/path.jvav) and [IP input](ip/host.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-4 | Implemented | Implement EOL, NOP and the maximum segment size option. |
| MUST-5 | Implemented | Parse the option area on input before state-specific processing. An option may apply only during the handshake. |
| MUST-6 | Implemented | Skip unrecognized, well-formed options. |
| MUST-68 | Implemented | Use lengths that include the kind and length octets. The two single-byte options are exceptions. |
| MUST-7 | Implemented | Reject invalid lengths before advancing past the end of the option area. |
| MUST-64 | Implemented | Read fields from byte offsets without requiring an aligned address. |
| MUST-14 | Implemented | Advertise local receive capacity on SYN and record the peer's MSS. |
| SHLD-5 | Implemented | IPv4 offers carry the computed maximum even when it differs from 536. |
| SHLD-5 | Implemented | IPv6 offers carry the computed maximum even when it differs from 1220. |
| MAY-3 | Implemented | Include MSS by default on a SYN with room for four option bytes. |
| MUST-15 | Implemented | Use 536 for IPv4 if the peer omits its MSS. |
| MUST-15 | Implemented | Use 1220 for IPv6 if the peer omits its MSS. |
| MUST-16 | Implemented | Take the minimum of the peer limit and the path limit, then budget for options and extensions. |
| SHLD-6 | Implemented | Recompute segmentation when a path shrinks or an in-band probe confirms a larger size. |
| MUST-65 | Implemented | Only SYN processing emits an MSS option. |
| MUST-67 | Implemented | Derive the offered limit from the receiving interface MTU and fixed headers. |
| MUST-69 | Implemented | Fill unused option bytes with zero to the 32-bit boundary. |
| MUST-2 | Implemented | Compute the one's-complement checksum with the IP pseudo-header on output. |
| MUST-3 | Implemented | Reject a checksum mismatch before TCP demultiplexing. |

## Initial sequence numbers and opening

See [the ISN generator](tcp/sequence.jvav), [local address selection](tcp/socket.jvav), [the connection table and backlog](tcp/engine.jvav) and [endpoint checks](tcp/path.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-8 | Implemented | Include a monotonic four-microsecond tick, advancing on repeated opens in one tick. |
| SHLD-1 | Implemented | Add a keyed HMAC-SHA-256 contribution over the ordered endpoint tuple. |
| MUST-9 | Implemented | Generate a private random key for each virtual host. The wire tuple alone does not supply that key. |
| MUST-10 | Implemented | Two compatible active opens can complete without a listener. |
| MUST-11 | Implemented | Each child retains the active or passive origin across SYN-RECEIVED. |
| MUST-41 | Implemented | Match an existing tuple before consulting the local listener. Closing the backlog leaves accepted children in service. |
| MUST-42 | Implemented | A half-open tuple does not prevent a listener from using that local port. |
| MUST-44 | Implemented | A wildcard source selects the attached interface address of the destination family. |
| MUST-45 | Implemented | Replies and retries retain the selected local address. Each joined subflow has its own tuple. |
| MUST-46 | Implemented | Reject a multicast or limited broadcast destination before opening. |
| MUST-57 | Implemented | Demultiplex only unicast packets addressed to this virtual interface. |

## Reset, shutdown and TIME-WAIT

See reset, finish, release and time_wait in [the state machine](tcp/engine.jvav) and the [socket lifetime operations](tcp/socket.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| SHLD-2 | Implemented | Check the reset sequence independently of any payload. Reset data never enters the application stream. |
| MUST-12 | Implemented | A failed handshake reports failure. An accepted reset breaks further stream I/O and records a reset notice. |
| MAY-1 | Omitted | Use `shutdown_write` for full-duplex half-close. A released handle can no longer read. |
| SHLD-3 | Limited | Explicit abort sends a reset. Normal release can discard unread input while sending an orderly FIN. |
| MUST-13 | Implemented | Retain the tuple for 240 seconds after active close and restart the interval on a repeated final FIN. |
| MAY-2 | Omitted | A new SYN cannot retire a protected TIME-WAIT tuple early. |
| SHLD-4 | Limited | The virtual stack uses the full timer even with timestamps. It does not implement timestamp-based early recycling. |

## Retransmission, ACK policy and small windows

See [the retransmission timer](tcp/recovery.jvav), [the receive path](tcp/engine.jvav), [batch delivery](ethernet/virtual_link.jvav) and [socket policy](tcp_settings.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-19 | Implemented | Use exponential RTO backoff and separate slow start from congestion avoidance. |
| MAY-4 | Omitted | Retries reconstruct the IP datagram. TCP does not request reuse of an IP identification value. |
| MUST-18 | Implemented | Exclude ambiguous retransmissions from RTT sampling. A valid timestamp echo can disambiguate a sample. |
| MUST-58 | Implemented | A cumulative ACK can cover multiple arrivals or ride on returning data. |
| SHLD-31 | Implemented | Save out-of-order ranges within the receive budget and ignore delivered duplicates. |
| MUST-59 | Implemented | Drain contiguous reassembly before acknowledging. The link finishes deferred replies after processing queued arrivals. Gaps and control signals retain prompt feedback. |
| MAY-13 | Implemented | Report a gap immediately, including SACK information when negotiated. |
| SHLD-18 | Implemented | A configurable delayed-ACK timer is available. Zero selects immediate feedback outside a batch. |
| MUST-40 | Implemented | Reject configured delays of 500 ms or more. The application must drive the simulation to service the deadline. |
| SHLD-19 | Implemented | A second in-order segment triggers the pending ACK. FIN, gaps and an exhausted window can force it earlier. |
| MUST-39 | Implemented | Threshold receive-window updates using half the buffer or an MSS, with an explicit reopening path. |
| MUST-49 | Implemented | The hop-limit socket option supplies the IPv4 TTL or IPv6 Hop Limit. |
| MUST-38 | Implemented | Suppress small partial-window sends while data is outstanding. Persist probes have their own rule. |
| SHLD-7 | Implemented | Set `no_delay` to false to enable Nagle coalescing. |
| MUST-17 | Implemented | Applications can restore immediate small writes with `no_delay`, which defaults to true. |

## Repeated loss and idle liveness

See [connection timers](tcp/engine.jvav), [timeout advice and probe state](tcp/flow.jvav), [notice delivery](tcp.jvav) and [encrypted keep-alives](tcp/crypt_stream.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-20 | Implemented | At R1 ask IP to reassess the route and next hop. A packet driver can accept a packet without confirming reachability. |
| MUST-20 | Implemented | At the delivery deadline cancel pending transmission and report timeout. |
| MUST-21 | Implemented | A positive `user_timeout` selects the local per-connection limit. |
| SHLD-9 | Implemented | A retransmission notice can be observed before the final timeout. |
| SHLD-10 | Implemented | Three consecutive timeout events trigger the R1 check. |
| SHLD-11 | Implemented | The default delivery timeout is five minutes. |
| MUST-22 | Implemented | Opening states use retransmission backoff, the path check and the local deadline. |
| MUST-23 | Implemented | Default SYN retries extend beyond three minutes. An explicit application deadline can end an open sooner. |
| MAY-5 | Implemented | Optional idle probing is independent of zero-window persistence. |
| MUST-24 | Implemented | `keep_alive` is selectable on each virtual socket. |
| MUST-25 | Implemented | New connections start with idle probing disabled. |
| MUST-26 | Implemented | Idle probes wait for the effective idle time with no outstanding segment or persist timer. |
| MUST-27 | Implemented | The application can set idle time and the interval between probes. With UTO negotiation the effective idle time exceeds the adopted timeout. |
| MUST-28 | Implemented | The initial idle time is 7200 seconds. |
| MUST-29 | Implemented | Even a request for one probe allows at least two unanswered probe intervals. Losing a single ACK cannot exhaust the allowance. |
| SHLD-12 | Implemented | Plain probes carry no data. An encrypted connection requests an authenticated rekey instead. |
| MAY-6 | Omitted | There is no option to append a dummy octet to an idle probe. |

## IP options and path information

See [IP dispatch](ip/host.jvav), [route selection](ip/routing.jvav) and [ICMP quotation matching](tcp/path.jvav). IP supports direct and gateway routes. The host does not forward transit packets or implement source routes. A TCP timestamp and an IPv4 Timestamp option are different features.

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-50 | Implemented | Unknown IP options have no TCP semantics. The IP decoder handles the IP envelope first. |
| MAY-10 | Omitted | The TCP socket does not offer an IP Timestamp option. |
| MAY-11 | Omitted | The TCP socket does not offer IP Record Route. |
| MUST-51 | Conditional | There is no active-open source-route list on a directly connected virtual segment. |
| MUST-52 | Conditional | There are no application and received source routes whose precedence must be resolved. |
| MUST-53 | Conditional | Passive opens have no completed source route to reverse. |
| SHLD-24 | Conditional | The virtual IP service does not supply later source-route updates. |
| MUST-54 | Implemented | Match the quoted addresses, ports and in-flight sequence before acting on ICMPv4 or ICMPv6. |
| SHLD-25 | Implemented | Report reachability errors to the application as a notice. |
| MUST-56 | Implemented | A network, host or source-route reachability report alone leaves TCP running. |
| SHLD-26 | Limited | A protocol or port error can end an unauthenticated open. Established streams retain their timeout, and fragmentation feedback adjusts the path MTU. |
| MUST-55 | Implemented | Ignore Source Quench without changing congestion state. |
| MUST-56 | Implemented | Record Time Exceeded without aborting the connection. |
| MUST-56 | Implemented | Record Parameter Problem without aborting the connection. |
| MUST-46 | Implemented | Reject invalid destinations on active open, including unspecified addresses. |
| MUST-63 | Implemented | Reject a SYN whose source is not a usable unicast address. |
| MUST-57 | Implemented | Ignore a SYN sent to a group or limited broadcast address. |

## Application control, segment validation and congestion control

See [stream operations](tcp.jvav), [socket options](tcp/socket.jvav), [challenge ACKs](tcp/engine.jvav) and [congestion growth](tcp/growth.jvav).

| ID | Result | Virtual behavior |
| --- | --- | --- |
| MUST-47 | Implemented | Read the last delivery notice or wait asynchronously for a new one. |
| SHLD-20 | Implemented | Notifications are opt-in. Cancel a pending wait or omit it entirely. |
| MUST-48 | Implemented | Choose a six-bit DSCP through the stack policy or socket. |
| SHLD-22 | Implemented | Preserve the six bits while processing ECN independently in the low two bits. |
| SHLD-21 | Implemented | Change the marking of subsequent packets with the `dscp` property. |
| SHLD-23 | Caller | Keep the traffic class stable unless a change is justified by the application. |
| MAY-9 | Implemented | Inspect the last accepted peer marking in the extensions snapshot. |
| MAY-14 | Omitted | There is no distinct application FLUSH command. Successful writes submit a prefix to the stream. |
| MUST-43 | Implemented | Active opens accept an optional local endpoint. A zero port requests an ephemeral port. |
| MAY-12 | Implemented | Check acceptable ACK ranges and use a rate-limited challenge for invalid acknowledgements before accepting data. |
| SHLD-8 | Implemented | Negotiate ECN by default. AccECN is an additional opt-in exchange. |
| MAY-18 | Implemented | CUBIC can replace the default NewReno policy. |

## Extension boundaries

The checklist above covers the TCP base document. The [virtual TCP guide](README.md#virtual-tcp-policy) describes the additional policies. [IANA TCP option assignments](https://www.iana.org/assignments/tcp-parameters/tcp-parameters.xhtml) are a wire registry. Recognizing a kind does not establish every behavior in the associated RFC. Deprecated alternatives such as T/TCP and TCP MD5 are not negotiated.

The implementation offers [PLPMTUD](https://www.rfc-editor.org/rfc/rfc4821.html), [Eifel detection](https://www.rfc-editor.org/rfc/rfc3522.html), [F-RTO](https://www.rfc-editor.org/rfc/rfc5682.html), [MPTCP v1](https://www.rfc-editor.org/rfc/rfc8684.html), [Fast Open](https://www.rfc-editor.org/rfc/rfc7413.html), [TCP-AO](https://www.rfc-editor.org/rfc/rfc5925.html), [Quick-Start](https://www.rfc-editor.org/rfc/rfc4782.html), [TCP-ENO](https://www.rfc-editor.org/rfc/rfc8547.html) and [tcpcrypt](https://www.rfc-editor.org/rfc/rfc8548.html). The model has no intermediate Quick-Start routers. ENO implements the Curve25519 tcpcrypt profile. Interoperation with independent implementations, including routers and middleboxes, is a separate verification task.
