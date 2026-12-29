# How a Video Session Works

This lesson follows one video frame through the Media Transport Library (MTL): from the application that sends it, over the wire as packets, to the application that receives it. It is for a C programmer who is new to MTL.
It assumes that you know what a packet, a NIC and a ring buffer are. Everything else is introduced where it is first needed, and each chapter uses only what the chapters before it gave.

Part 1 says what a session must do and where its code runs. Part 2 follows the sending side, Part 3 the receiving side. Part 4 covers the life of a session, where its code is, how to make typical changes, and one optional feature from end to end.

Every number is for 1080p59.94, 4:2:2 10-bit, with the default block packing, unless a format is named. The [RL pacing guide](../performance/rl_pacing.md) explains in depth how the NIC's rate limiter times the packets; this lesson only shows where that fits.
The reference tables for the code are in the knowledge base, [Session Hot Path Shape](../../.github/copilot-docs/mtl-knowledge-base.md#session-hot-path-shape).

## Part 1: What a session does

### 1. Frames in, frames out

A **video session** is one video stream that an application creates and MTL runs. A **TX session** sends a stream, an **RX session** receives one. The application creates them with `st20_tx_create()` and `st20_rx_create()`.
Each takes a struct of options, the session's **ops** (`struct st20_tx_ops`, `struct st20_rx_ops`): the format, the addresses, and the callbacks.

The stream follows **ST 2110-20**, the SMPTE standard for uncompressed video over IP. The video is a sequence of **frames**, whole pictures. A 1080p59.94 frame has 1920 × 1080 pixels, and one comes every 16.683 ms (59.94 frames per second, exactly 60000/1001).
At 4:2:2 10-bit two pixels take 5 bytes, so a line is 4800 bytes and a frame 5,184,000 bytes. The stream is about 2.6 Gb/s.

The frames live in **frame buffers**, `framebuff_cnt` of them, which the session allocates when it is created. A frame buffer passes between the application and MTL by calls:

- TX: MTL asks the application for the next frame to send with the callback `get_next_frame()`. The application has filled that buffer. It does not touch it again until MTL hands it back with `notify_frame_done()`.
- RX: MTL hands each received frame to the application with `notify_frame_ready()`. The application gives the buffer back with `st20_rx_put_framebuff()` when it is done with it.

![The sender's application hands frame buffers to the TX session and gets them back; packets cross the wire; the RX session hands rebuilt frames to the receiver's application, which gives them back](../png/video_session/big_picture.svg)

Between those calls MTL cuts the frame into packets, sends each packet at its time, receives the packets at the other end and puts the frame back together. This lesson is about that part.

Most applications use the **pipeline API** instead (`st20p_tx_create()`, `st20p_rx_create()`; the code is in `lib/src/st2110/pipeline/`). It creates the same session underneath, makes these calls for the application, and can convert pixel formats.
Compressed video (ST 2110-22, `st22_tx_create()`) and RTP-level sessions, whose application hands MTL ready packets, run on the same session code. Chapter 6 shows how.

### 2. A frame becomes packets

A frame is far larger than a packet, so MTL cuts it into pieces. Each piece is the payload of one UDP packet. The packet carries an **RTP** header (RFC 3550, the usual header for media over UDP), and after it an RFC 4175 header that says which part of the frame the payload is.

With **block packing** (`ST20_PACKING_BPM`, the default) every payload is 1260 bytes, 504 pixels, except the last. A frame of 5,184,000 bytes takes 4115 packets, and the last one carries 360 bytes.
A payload simply continues where the one before it ended, so some packets hold the end of one line and the start of the next. Such a packet carries a second row header of 6 bytes; 1028 of the 4115 do.

The headers take 62 bytes: Ethernet 14, IPv4 20, UDP 8, RTP 12 and RFC 4175 8. A full packet is 1322 bytes.

![The first lines of a frame cut into 1260-byte payloads, packets 3 and 7 crossing a line end, and the header layout of one packet](../png/video_session/packets.svg)

Most of the header is the same in every packet of a session: the addresses and the ports. MTL writes it once, when the session is created, into a **header template**. It copies the template into each packet and then fills in what changes.

| Field | Changes | Tells the receiver |
|---|---|---|
| sequence number: 16 bits in RTP, 16 more in the RFC 4175 header | +1 every packet | the order of the packets; a gap is a lost packet |
| RTP timestamp | once a frame | which frame the packet belongs to (chapter 3) |
| marker bit | set in the last packet of a frame | this is the frame's last packet |
| row length, row number, row offset | every packet | the payload's size, its line, and its first pixel in the line |

The **packet index** is the position of a packet in its frame, 0 to 4114. **Packet 0** is the first packet of a frame. The sender knows the index as it builds the packet; the receiver works it out from the sequence number (chapter 10).

### 3. When each packet must leave

A receiver has only a small buffer for each stream. So ST 2110-21, the timing part of the standard, says when the packets may arrive: spread evenly over the frame time, not in bursts. Sending each packet at its time is **pacing**.

Senders and receivers share one clock, **PTP** time (from the Precision Time Protocol). The frames sit on a grid of that clock: frame *N* of a stream begins *N* frame times after the PTP epoch. MTL calls that frame number the frame's **epoch**.

Within its frame time a frame's packets are spread over the **active time**, 1080/1125 of the frame time: 16.016 ms. One packet time, **Trs**, is the active time divided by the packets: 16.016 ms / 4115 = 3.892 µs.
The packets do not start when the frame begins, but **TRoffset** later: 43/1125 of the frame time, 0.638 ms. Between the last packet of one frame and the first of the next, the stream therefore pauses for about 0.67 ms.

So every packet has a **target**: the time at which it should leave the NIC. Packet *j*'s target is packet 0's target plus *j* × Trs.
Packet 0's target is the frame's start plus TRoffset, minus a few Trs: MTL sends a little ahead, so that every packet is in the receiver's buffer when the receiver needs it ([RL pacing guide, chapter 1](../performance/rl_pacing.md#1-what-on-time-means)).

By default the frame's RTP timestamp is packet 0's target, read on the 90 kHz media clock. So the RTP timestamps of two frames in a row differ by 1501 or 1502 (90000 / 59.94 = 1501.5).

![One frame time on the PTP clock: TRoffset, then 4115 packets one Trs apart over the active time, then a pause; a zoom shows the targets of the first packets](../png/video_session/targets.svg)

A target is a PTP time. The CPU reads its own clock, the **TSC** (timestamp counter), much faster. So when a frame begins, MTL computes the TSC time of its packet 0 once, and writes the targets on both clocks into the packets (chapter 7).

### 4. Schedulers, tasklets and visits

A 1080p59.94 stream needs a packet every 3.9 µs. An interrupt or a system call per packet would cost more than that. So MTL drives the NIC from user space with **DPDK** (the Data Plane Development Kit), whose drivers use no interrupts.
A core asks a NIC queue for the packets that have arrived, or hands it packets to send, in calls that return at once; MTL wraps them as `mt_rxq_burst()` and `mt_txq_burst()`. A packet lives in an **mbuf**, a DPDK buffer taken from a pool, a **mempool**. DPDK also brings the lock-free ring buffer that MTL uses, `rte_ring`.

Polling needs a core that keeps asking. In MTL that core is a **scheduler**: a thread, normally pinned to one CPU core, that calls a list of functions in a loop (`sch_tasklet_func()` in `lib/src/mt_sch.c`). The functions are **tasklets**.
A tasklet does what it can do now, and returns 1 (`MTL_TASKLET_HAS_PENDING`) if it will have more to do soon, or 0 (`MTL_TASKLET_ALL_DONE`). When all the tasklets of a loop return 0, the scheduler may sleep a little.

A tasklet must never wait. The scheduler calls the next tasklet only after this one returns, so a tasklet that waits for a time, a lock or the application delays every other session on that core. A tasklet waits by returning, and looks again in the next loop.

Each scheduler has a **manager** for each kind of session: it holds the sessions placed on that scheduler. Three tasklets serve video:

- the **TX video manager** tasklet, `tvs_tasklet_handler()`, builds the packets of each TX session;
- the **video transmitter** tasklet, `video_trs_tasklet_handler()`, sends them at their targets (chapter 5 says why sending is separate);
- the **RX video manager** tasklet, `rvs_tasklet_handler()`, handles the received packets of each RX session.

Each of them loops over its sessions. One session's turn is a **visit**.

![One loop of a scheduler: the TX video manager, the video transmitter and the RX video manager each visit their sessions and return; below, the data path on the scheduler cores and the control plane on the application's threads](../png/video_session/scheduler.svg)

This gives MTL two worlds. The **data path** is the code that the scheduler cores run: visits, packets, frames. It must be fast and must never block: no `malloc()`, no mutex, no sleep, no log line at info level.
The **control plane** is the code that the application's own threads run: creating, changing and freeing sessions. It may allocate, lock and wait. A session is made in the control plane and then visited in the data path. Calling control-plane code from the data path is the most common way to break the timing.

## Part 2: Sending

### 5. Builder, ring and transmitter

Two tasklets serve a TX session, because sending has two jobs with different needs. Building a packet takes CPU time, but it may happen any time before the target. Handing the packet to the NIC is cheap, but it must happen at the target. If one tasklet did both, each build would delay the next send.

So the **builder**, the TX video manager's visit to the session, builds packets ahead and puts them into a ring. The **transmitter**'s visit takes them out and hands them to the NIC at their targets.
Each session port has its own ring: an `rte_ring` of 512 packets with one producer and one consumer, which needs no lock. 512 packets are about 2 ms of the stream, so that is how far the builder can work ahead.

The builder works in **bulks** of 4 packets: a visit builds one bulk and puts it into the ring whole. A frame of 4115 packets is 1028 full bulks and a last bulk of 3 packets.
The builder fills that last bulk with a **dummy**, an entry that the transmitter frees without sending. So every bulk has 4 entries, and packet 0 of the next frame always starts a new bulk.

The builder writes each packet's target into its mbuf, in private fields that the transmitter reads (`st_tx_mbuf_set_tsc()` and its neighbours in `lib/src/mt_main.h`). The ring carries only the mbufs, and it is the only thing the two tasklets share.

![The builder's visit builds a bulk of 4 packets and stamps their targets; the ring holds 512 packets; the transmitter's visit takes a bulk out, holds it to its target and hands it to the NIC; the last bulk of a frame ends with a dummy](../png/video_session/handoff.svg)

When the ring is full, the builder's visit ends: it is far enough ahead. When the ring is empty, or the next bulk is not due, the transmitter's visit ends. Neither waits.
A bulk that does not fit into the ring, or that the NIC takes only in part, is kept in the session's **inflight** array and goes first at the next visit. It is never dropped: a gap in the sequence numbers would read as a lost packet at the receiver.

### 6. One shape for every object

The builder, the transmitter and the RX session (Part 3) are the three objects of the video data path. Each of them serves several kinds of session:

- the builder serves three **formats**: `st20`, uncompressed ST 2110-20 frames; `st22`, compressed ST 2110-22 frames; and `rtp`, RTP-level sessions, whose application hands MTL ready RTP packets;
- the transmitter serves the **pacing ways**, the ways to make a packet leave at its target (chapter 8);
- the RX session serves the packet **kinds** st20, st22, rtp, and header split, where the NIC puts each packet's header and payload into separate buffers.

Most of the work is the same for all of them, and a few steps differ. A test of the format at every packet would cost time on every packet. A function pointer per packet would cost more, because the compiler cannot inline a call through it. So the three objects share one shape.

- When the session is attached (chapter 12), a **selector** chooses the session's **variant**, a function for its format or way, and stores it in a pointer in the session: `s->build_burst`, `s->handle_burst` or `s->pacing_burst[port]`. The visit calls the variant through that pointer, once a visit, never once a packet.
- The variant calls a one-line **level**, which passes a const **ops table** to the **run function**.
- The run function is the whole flow of a builder visit (`tv_session_run()`), a transmitter visit (`video_trs_pace()`), or one received packet (`rv_handle_pkt()`), in the order it happens. To read it is to read what the object does.
- The ops table holds the **jobs**, one function for each step that differs. A NULL member means "this kind has no such step", and the run function skips it.

![The same seven levels in the TX builder, RX and the transmitter: manager tasklet, session visit, variant pointer set by the selector, variant, level, run function and ops table](../png/video_session/shape.svg)

The table is a constant, and the run function is inlined into each variant. So the compiler knows which job every member is: it calls the job directly or inlines it, and drops the test of a NULL member. Each variant becomes straight code for its format.
The level is what lets the compiler fold the table early enough; the knowledge base has the rules ([GCC rules for the ops tables](../../.github/copilot-docs/mtl-knowledge-base.md#gcc-rules-for-the-ops-tables)).

The steps of a run function run at different rates. **Frame begin** and **frame end** run once a frame: they take a frame from the application, or hand one to it. The packet jobs run once a packet, 4115 times a frame. Chapters 7 to 9 show each run function with its st20 table.

### 7. One TX visit

A builder visit is `tv_session_visit()`. It first deals with a link change, if one happened (chapter 12), and runs the optional features of a visit (`tv_visit_features()`): the resending of packets that a receiver reports lost (RTCP, chapter 15), and the vsync event, a callback at each frame start of the PTP grid. Then it calls `s->build_burst`.
For an st20 session that is `tv_build_st20_burst()`, which through the level `tv_st20_run()` runs `tv_session_run()` with the table `tv_st20_ops`.

Any step can end the visit. It then records why in `s->stat_build_ret_code`: an `STI_*` code from `lib/src/st2110/st_err.h`, which the statistics show. The next visit starts again from the top.

1. **`tv_burst_begin()`**: is there room in the ring? A bulk waiting in inflight goes into the ring first.
2. **Frame begin**, when no frame is in progress (`tv_frame_needed()`): `tv_st20_frame_begin()`.
   - A session that reclaims frames first looks (`tv_frames_out()`) whether the NIC still holds an earlier frame; while it does, the visit ends and the next visit looks again.
   - It asks the application for its next frame (`get_next_frame()`). If none is ready, the visit ends and the next visit asks again.
   - It checks the frame and takes it (`tv_frames_take()`).
   - It computes the frame's targets (`tv_pacing_sync()`): which epoch the frame goes into, and the TSC time of its packet 0.
   - It sets the frame's RTP timestamp (`tv_pacing_rtp_stamp()`).

   The function is `__rte_noinline`. It runs once a frame, and keeping it out of line keeps its locals off the stack of the packet loop.
3. **`wait`**: `tv_st20_bulk_wait()`. In slice mode the application fills the frame line by line, and this asks whether the lines of the bulk are ready.
4. **`alloc`**: `tv_bulk_alloc()` takes 4 mbufs per port from the session's mempools.
5. **`packetize`**: `tv_st20_build_pkts()`, the loop over the 4 packets. For each, it copies the header template and fills in the fields of chapter 2 (`tv_build_st20_hdr()`), adds the payload (`tv_build_st20_chain()` or `tv_build_st20()`), and writes the target (`tv_pacing_stamp_at()`). With two ports it also builds the copy for the second port (chapter 11).
6. **`tv_burst_enqueue()`** puts the bulk into each port's ring.
7. **Frame end**, past the last packet: `tv_st20_frame_end()` counts the frame and lets go of it (`tv_frames_build_put()`).

![The steps of tv_session_run() as a flow chart, with the visit's exits and their STI codes, beside the st20, st22 and rtp tables](../png/video_session/tx_run.svg)

**The payload without a copy.** Where the NIC can send a packet from two buffers, MTL does not copy the payload. Each packet is a header mbuf chained to a second mbuf that points into the application's frame buffer (`tv_build_st20_chain()`). The frame is then in use until the NIC has sent the last of its packets.
So the frame counts who holds it. The builder holds it from frame begin to frame end, and each packet holds it until DPDK frees the packet's mbuf after sending. The last release calls `tv_frame_free_cb()`, and `tv_frames_put()` hands the frame back with `notify_frame_done()`. This is why the application gets a frame back only once it is on the wire.
Without chaining, `tv_build_st20()` copies the payload, and the frame goes back at frame end.

The other tables use the same run function. `tv_st22_ops` has the same five steps for compressed frames, whose number of packets changes from frame to frame. `tv_rtp_ops` has no frame begin and no frame end: its `alloc` job takes the application's ready packets (`tv_rtp_alloc_bulk()`).

### 8. The transmitter and the pacing ways

The transmitter tasklet visits each TX session of its scheduler (`video_trs_session_visit()`), and in each session each port. For a port it calls `s->pacing_burst[port]`, the variant for the port's **pacing way**, which says what makes a packet leave at its target.
The way is set for the whole MTL instance (`mtl_init_params.pacing`), and `st_video_trs_select_pacing_burst()` picks the variant at attach. Under `ST21_TX_PACING_WAY_AUTO` a port can fall back to another way when its NIC lacks a feature, where an explicit way fails instead; the [RL pacing guide, chapter 2](../performance/rl_pacing.md#2-who-times-the-packets) lists the cases.

![The first 8 packets of a frame under TSC, BE, TSN and RL: who holds each packet until its target, and when the packets reach the wire](../png/video_session/pacing_ways.svg)

Four ways share one run function, `video_trs_pace()`. Their table, `struct video_trs_way_ops`, has four members: the clock the targets are read on (`clock`), how to read a packet's target (`target_of`), the NIC call (`xmit`), and whether only packet 0 is paced (`pkt0_only`). One visit to a port:

1. If a bulk is held, wait for its target (`video_trs_target_wait()`): not due yet, return.
2. Send what the NIC refused last time (`video_trs_inflight_xmit()`).
3. Take a bulk out of the ring (`video_trs_ring_empty()`), and free its dummies (`video_trs_valid_bulk()`).
4. Hold the bulk until the target of its first packet (`video_trs_hold()`), or send it (`video_trs_send()`).

| Pacing way | Table | Who holds a packet until its target |
|---|---|---|
| `ST21_TX_PACING_WAY_TSC`, `_TSC_NARROW` | `video_trs_tsc_ops` | The CPU, on the TSC. The 4 packets of a bulk leave together at the first one's target; TSC_NARROW uses bulks of 1. |
| `ST21_TX_PACING_WAY_PTP` | `video_trs_ptp_ops` | The CPU, as with TSC, but on the PTP clock. |
| `ST21_TX_PACING_WAY_BE` | `video_trs_be_ops` | The CPU, for packet 0 only. The rest of the frame goes one packet a visit, as fast as the visits come. |
| `ST21_TX_PACING_WAY_TSN` | `video_trs_tsn_ops` | The NIC. The CPU marks each packet with its launch time (`video_trs_tsn_stamp()`) and hands it over early, and the NIC sends it then. `clock` is NULL, so the CPU never waits. |
| `ST21_TX_PACING_WAY_RL` | none | The NIC's rate limiter, which sends one packet per Trs from the port's queue. The CPU keeps the queue filled. |

A held bulk does not hold the core. The visit returns, and returns 1 (pending) when the target is near, so that the scheduler does not sleep past it.

**RL pacing**, which the default `ST21_TX_PACING_WAY_AUTO` picks on a port whose driver supports the rate limiter (the ice PF and iavf VF drivers of the E810 and E830 NICs; otherwise it picks TSC), has its own run function, `video_trs_rl_pace()`, because there the NIC, not the CPU, spaces the packets. The builder of an RL port writes a target into packet 0 only.
The CPU just has to keep the NIC queue from running empty: easy in the middle of a frame, hard at packet 0, after the pause between frames. MTL queues padding packets ahead of packet 0, sized so that the NIC reaches packet 0 just after its target.
The [RL pacing guide](../performance/rl_pacing.md) explains all of it, from [chapter 3](../performance/rl_pacing.md#3-why-the-first-packet-of-a-frame-is-the-hard-one) on.

When a frame's packet 0 goes out, the transmitter calls back into the builder's code, `tv_frame_tx_start()`, which sends the frame's user meta packet if it has one.
An IPMX session also sends a report right before packet 0 (chapter 15).

## Part 3: Receiving

### 9. One RX visit

On the receiving side the NIC normally steers the session's packets into a receive queue of the session's own, one per port, by a flow rule on the destination address and port that attach sets up. The RX video manager tasklet visits each RX session (`rv_session_visit()`).
For each port it takes up to 128 packets out of the queue in one `mt_rxq_burst()`: a **burst**. It passes the burst to `rv_burst()`, which calls the session's variant, `s->handle_burst`.

The selector `rv_select_handle_burst()` chooses the variant from the kind and the optional features, out of seven. Each variant is an instance of one packet loop, `rv_handle_burst()`, with the packet handler and the loop's options fixed.
`rv_handle_plain_st20_burst()` serves an st20 session with none of the optional features; `rv_handle_st20_burst()` serves one with any of them. The selector runs again when format detection ends (chapter 12).

For each packet the loop calls the handler, `rv_handle_st20_pkt()`, which runs the RX run function, `rv_handle_pkt()`, with the table `rv_st20_ops`. The jobs keep what they find in a `struct rv_pkt` on the stack.
Each returns `RV_PKT_NEXT` to go on, or 0 or a negative error to end the packet. A dropped packet is counted in a statistic named for the reason.

![The RX visit takes a burst per port and loops over its packets; each packet runs the jobs of rv_st20_ops in order, and a matrix shows which jobs the st20, st22, header split and rtp tables have](../png/video_session/rx_run.svg)

The jobs, in order:

- `parse` finds the headers, and reads the RTP timestamp, the sequence number and the row fields.
- `check_hdr` checks the RTP payload type and the SSRC, the sender's stream ID, if the ops set them, and drops a second-field packet in a progressive session.
- `check_mbuf` drops a packet that the NIC split over two mbufs.
- `find_slot` finds the frame the packet belongs to (chapter 10).
- `place_user_meta` copies a user meta packet, an MTL extension, and ends it.
- `check_payload` works out where the payload goes in the frame, and drops a packet whose payload would not fit.
- `find_idx` works out the packet index and marks it (chapter 10).
- `time` feeds the optional timing parser (`st_rx_timing_parser.c`), which checks the arrival times against ST 2110-21.
- `place` copies the payload into the frame buffer (`rv_frame_memcpy()`).
- `account` adds the payload's bytes, and says whether the frame is full; if it is, `frame_end` delivers it.

After the bursts the visit starts the DMA copies it queued, if the session copies by DMA ([RX DMA offload](../design.md#441-rx-dma-offload)), and runs the optional features of a visit (`rv_visit_features()`): the vsync event, and the RTCP requests that ask the sender to resend lost packets. An IPMX session then reads the sender's reports (chapter 15).

### 10. Slots: a frame put back together

The packets of a frame arrive one by one, and some can be lost, duplicated or out of order. The RX session gathers them in a **slot**: the state of one frame being received.
A slot holds the frame's RTP timestamp, the frame buffer it fills, a **bitmap** with one bit per packet index, and the count of bytes received. A session on one port, without RTCP and without an additional packet lcore (a second thread that handles the packets), has one slot; chapter 11 shows why two ports need two. An additional packet lcore makes two slots too, because two threads work on the session.

![A packet finds the slot by its timestamp, its index from the sequence number marks the bitmap, and its row fields give its byte offset; a new timestamp opens the slot in seven steps; a full frame is delivered](../png/video_session/slots.svg)

**Finding the slot.** The packet's RTP timestamp says which frame it belongs to. `find_slot` compares it with the slot's timestamp (`rv_slots_find()`, a short inlined loop). Nearly always they match: 4114 of a frame's 4115 packets just find their slot.

**Opening the slot.** The first packet with a new timestamp opens the slot again, once a frame. `rv_slots_open()` is `__rte_noinline`, as the TX frame begin is.

1. A timestamp older than the slot's belongs to a frame that is already over: the packet is dropped (`rv_slots_in_past()`).
2. If DMA is still copying the old frame, the copies are finished first (`rv_slots_dma_wait()`).
3. The frame still on the slot is closed (`rv_slot_close()`). If it is not full, it is incomplete (see below).
4. A loss that a full frame deferred, while its late redundant copies could still arrive, is charged now (`rv_slot_charge_pending()`).
5. The slot is reset: the new timestamp, and the packet counts back to 0 (`rv_slot_reset()`).
6. The slot takes a free frame buffer (`rv_slot_take_frame()`). If the application holds all of them, the packet is dropped, and the rest of the frame with it.
7. The frame begins (`rv_slot_begin_frame()`): the slot notes the arrival time of the first packet and clears the bitmap.

**Marking the packet.** `find_idx` turns the sequence number into the packet index. The frame's first packet gives the base: its index follows from its place in the frame, and the base is its sequence number minus its index. Each later packet's index is its sequence number minus the base.
`rv_pkt_mark_idx()` then tests and sets the packet's bit in the bitmap. A bit that is already set means a duplicate: the packet is dropped and counted as redundant. The bitmap is sized at attach with room to spare, here 810 bytes, for up to 6480 packets.

**Placing the payload.** The row number and row offset give the payload's byte offset in the frame: line × 4800 + pixel / 2 × 5. `place` copies the payload there. A packet that arrives out of order still lands in its place.

**Delivering the frame.** `account` adds the payload's bytes to the slot. When the slot holds all 5,184,000 bytes the frame is full, and `frame_end` delivers it with `notify_frame_ready()` and the status `ST_FRAME_STATUS_COMPLETE` (`rv_st20_frame_end()`, `rv_st20_frame_deliver()`).
A frame that a new timestamp closes before it is full is incomplete. The session counts its missing packets. If the application asked for incomplete frames (`ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME`), it delivers the frame with `ST_FRAME_STATUS_CORRUPTED`; otherwise it puts the buffer straight back into the pool.

### 11. Redundancy: two ports, one stream

**ST 2022-7** lets a stream survive a lost packet, or even a failed network, by sending it twice over two separate networks. A session with `num_port` 2 has a **primary** port, P, and a **redundant** port, R.

On TX the builder builds every packet twice. The R copy gets R's header template, with the addresses of the second network, and the same RTP header and payload as the P packet: the same sequence number, timestamp and row fields.
`tv_build_st20_redundant()` copies them; `tv_build_st20_redundant_chain()` shares the payload instead. Both copies get the same target. Each port has its own ring, and the transmitter visits each port in turn, so each port is paced on its own.

On RX both ports feed the same slots. A bit in the bitmap does not care which port its packet came by. The first copy of a packet sets the bit and is placed; the second finds the bit set and is dropped as redundant. A packet lost on one port is filled in by its copy from the other.

![The builder sends packet j on P and a copy on R over two networks; packet 5 is lost on network A; at the receiver both ports fill the same bitmap, R's copy fills the gap, and a second slot takes the next frame](../png/video_session/redundancy.svg)

The two networks do not deliver at the same time. If R runs a little behind P, R's last packets of frame N arrive after P's first packets of frame N+1. So a session with two ports has two slots.
A new timestamp opens the other slot, and the older frame keeps its slot while its late copies arrive, until that slot is needed again two frames later. A copy that arrives after its frame was delivered finds its slot without a frame, and is dropped as redundant too. RTCP retransmission (`ST20_RX_FLAG_ENABLE_RTCP`) also uses two slots, because a resent packet arrives late.

The delivered frame says how it was made. `ST_FRAME_STATUS_COMPLETE` means that one port alone brought every packet. `ST_FRAME_STATUS_RECONSTRUCTED` means that neither did, and the frame is whole only because the two were merged.
The statistics count, per port, the frames it brought whole (`frames`) and those it brought in part (`frames_partial`).

## Part 4: Working on the code

### 12. A session's life

So far the session was running. This chapter is about how it starts, what can happen to it, and how it ends. Most of it is control plane.

![st20_tx_create() checks the ops, picks a scheduler, starts its tasklets and attaches the session; then the data path visits it, rare events change it, and st20_tx_free() detaches and frees it](../png/video_session/lifecycle.svg)

**Create.** `st20_tx_create()`:

1. checks the ops (`tv_ops_check()`), and leaves out ports whose link is down (`tv_ops_prune_down_ports()`);
2. picks a scheduler with room for the session's bandwidth, its **quota** ([Scheduler quota](../design.md#22-scheduler-quota));
3. starts that scheduler's video tasklets, if this is its first TX video session (`st_tx_video_sessions_sch_init()`);
4. attaches the session to the scheduler's manager (`tv_mgr_attach()`). `tv_attach()` prepares all that the data path will use, so that a visit never allocates:
   - the format: packet sizes and counts (`tv_init_pkt()`);
   - per port: a TX queue on the NIC, the ring and the header template (`tv_init_hdr()`);
   - the frame buffers and the mempools (`tv_init_sw()`);
   - pacing: Trs and TRoffset, and for RL the measured rate of the NIC queue (`tv_init_pacing()`, `tv_pacing_train()`);
   - the variants: `tv_select_build_burst()`, and per port `tv_select_pacing_bursts()`;
5. marks the session active. The next loop of the scheduler visits it.

`st20_rx_create()` follows the same order with `rv_` names. Its `rv_attach()` gets the RX queues and their flow rules (`rv_init_hw()`), the frames and slots (`rv_init_sw()`), joins the multicast group (`rv_init_mcast()`), and selects the variant (`rv_select_handle_burst()`).

A step never cleans up after itself. When one fails, `tv_attach()` or `rv_attach()` calls `tv_uinit()` or `rv_uinit()`, which free whatever is there, in the reverse order of the steps.

**Run.** The scheduler visits the session every loop. Every `dump_period_s`, 10 s by default, MTL's statistics thread calls each manager's statistics function (`tv_sessions_stat()`, `rv_sessions_stat()`), which logs what changed since the last period.

**Events.** A few things change a running session, and each is handled where that is cheap and safe.

- A link goes down and up again: the builder's own visit sees it (`tv_visit_link()`), drops the packets it holds, and starts the next frame on a new epoch (`tv_link_resync()`).
- A TX queue fails: the transmitter's visit starts the recovery (`tv_queue_fatal_error()`), which gets a new queue.
- The application changes the destination (`st20_tx_update_destination()`) or the source (`st20_rx_update_source()`): its own thread rewrites the header template or the flow rule, under the session's lock.
- An RX session with format detection (`ST20_RX_FLAG_AUTO_DETECT`) learns the format from the first frames. Then it allocates the frames, and selects the variant again (`rv_detect_apply()`).

**Free.** `st20_tx_free()` detaches the session from its manager under the session's lock, so that no visit runs while it does. It logs the final statistics, frees everything in the reverse order of create (`tv_detach()`), and gives the quota back to the scheduler.

### 13. Where the code is

Each object's code is split into files by how often it runs. The filename answers the first question you have about a function: does it run per packet?
The **data-path file** of an object holds everything that a visit reaches on a normal stream: the tasklet, the visit, the variants, the tables, the run function, the jobs, frame begin and end, and the packet builders. The other files hold what runs once a session or more rarely.

All the files are in `lib/src/st2110/`. Each is ordered bottom-up: a function's callees are above it, and the entry points are at the end. Read a data-path file from the end to go down one level at a time: the tasklet, the visit, the variants, the run function, the jobs.

The split keeps three rules:

- A data-path file holds no `malloc()`, mutex or info log, and a setup file holds no `__rte_always_inline`.
- A function is `static` unless another file of its object calls it. Then it is declared `MT_PRIVATE` in the object's `st_tx_video_priv.h` or `st_rx_video_priv.h`: hidden, so `libmtl.so` does not export it and a call to it stays direct.
- Nothing that runs per packet or per frame calls into another file, so the compiler can inline all of it.

| To find | Look at |
|---|---|
| the builder visit | `tvs_tasklet_handler()`, `tv_session_visit()`, `tv_session_run()` and `tv_st20_ops` in `st_tx_video_build.c` |
| a frame begin | `tv_st20_frame_begin()`, `tv_st22_frame_begin()` |
| how a packet is built | `tv_st20_build_pkts()`, `tv_build_st20_hdr()`, `tv_build_st20_chain()`; the steps shared by all formats in `st_tx_pkt.h` |
| targets and RTP timestamps | `tv_pacing_sync()`, `tv_pacing_rtp_stamp()`, `tv_pacing_stamp_at()` |
| a TX frame handed back | `tv_frames_build_put()`, `tv_frames_put()`, `tv_frame_free_cb()` |
| the transmitter | `video_trs_tasklet_handler()`, `video_trs_session_visit()`, `video_trs_pace()`, the `video_trs_*_ops` tables in `st_video_transmitter.c` |
| RL pacing | `video_trs_rl_pace()`, and the [RL pacing guide's code map](../performance/rl_pacing.md#23-code-and-test-map) |
| the RX visit | `rvs_tasklet_handler()`, `rv_session_visit()`, `rv_burst()`, `rv_handle_burst()` in `st_rx_video_handle.c` |
| one RX packet | `rv_handle_pkt()`, `rv_st20_ops` and its `rv_st20_pkt_*()` jobs |
| slots | `rv_slots_find()`, `rv_slots_open()`, `rv_slot_close()`, `rv_pkt_mark_idx()` |
| an RX frame delivered | `rv_st20_frame_end()`, `rv_st20_frame_deliver()` |
| the variant choice | `tv_select_build_burst()`, `rv_select_handle_burst()`, `st_video_trs_select_pacing_burst()` |
| attach, detach and events | `tv_attach()`, `tv_detach()` in `st_tx_video_session.c`; `tv_init_pacing()`, `tv_pacing_train()`, `tv_select_pacing_bursts()` in `st_tx_video_pacing.c`; `rv_attach()`, `rv_detach()` in `st_rx_video_session.c` |
| IPMX (chapter 15) | `lib/src/ipmx/`; the names of the calls to it hold `ipmx_` |
| statistics | `tv_stat_collect()`, `tv_stat_log()` in `st_tx_video_stats.c`; `rv_stat()` in `st_rx_video_stats.c` |
| the public functions | `st20_tx_*()` and `st22_tx_*()` in `st_tx_video_api.c`; `st20_rx_*()` and `st22_rx_*()` in `st_rx_video_api.c` |
| the session structs, the stop codes | `st_header.h`; `enum sti_ret_code` in `st_err.h` |

The knowledge base lists every variant, every job and its return convention ([Session Hot Path Shape](../../.github/copilot-docs/mtl-knowledge-base.md#session-hot-path-shape)). The unit tests of the sessions are in `tests/unit/session/`: `st20_tx/` for the builder and transmitter, `st20/` for RX.

### 14. Recipes for typical changes

Read the C rules first ([C coding instructions](../../.github/instructions/mtl-c-coding.instructions.md)). Pin every change with a test at the cheapest tier: the unit tests run without a NIC (`./build.sh unit`).

**Fix something in one format.** Find the job in that format's table, for example `tv_st22_ops` for a fault in the st22 builder, or `rv_st22_ops` for one in st22 receiving. The fix goes into that job, in the data-path file.
A job belongs to its table, unless its name says it is shared (`rv_pkt_*()` by the RX kinds, `st_tx_*()` by the TX formats), so a fix there cannot change another format. Do not add a test of the session's kind (`tv_is_st22_frame()`, `rv_is_st22()`, `ops.type`) to a run function: a step that differs by format is a member of the table.
The oracle tests, `st20_tx/build_oracle_test.cpp` and `st20/rx_oracle_test.cpp`, show how to check packets and frames byte for byte.

**Add a per-frame check.** It runs once a frame, so it may test any flag of the ops.

- TX: a step in `tv_st20_frame_begin()`, and in `tv_st22_frame_begin()` if it applies there, at its place in the order. To stop the frame it returns a negated `STI_*` code, a new one in `st_err.h`; the next visit tries again. `st20_tx/frame_begin_test.cpp` tests the frame begins.
- RX: in `rv_slots_open()` for a check at the start of a frame, or in `rv_st20_frame_deliver()` for one on the whole frame.
- Transmitter: at packet 0, in `video_trs_pace()` where `video_trs_starts_frame()`, and in `video_trs_rl_pkt0_wait()` for RL.

Never put a per-frame check into a packet job, where it would run 4115 times a frame.

**Add a per-packet step.** Make it a job: a member of the table, NULL for the kinds that do not need it, tested in the run function (`if (kind->x)`), where the compiler drops the test for a NULL member.
If a feature turns it on, keep the feature's state behind a pointer that attach sets, NULL when the feature is off, and test that pointer. An RX feature that the packet loop must test also adds a term to the plain predicate of `rv_select_handle_burst()`, so that its sessions leave `rv_handle_plain_st20_burst()`; `st20/rx_burst_select_test.cpp` fails until it does.
See [How to add something](../../.github/copilot-docs/mtl-knowledge-base.md#how-to-add-something), and chapter 15 for a feature that does this.

**Add a stat.**

1. The counter. One that the application may read goes into the public `struct st20_tx_user_stats` or `struct st20_rx_user_stats` (`include/st20_api.h`), as a `uint64_t` count; that changes the API. One for the log only goes into the session's struct in `st_header.h`.
2. Count it where it happens, in the data-path file. The data path is its only writer, so a plain `++` is enough.
3. Log it in the stats file, in `tv_stat_log()` or `rv_stat()`, as the change since the last period, and only when it changed.
4. Test it in `st20_tx/session_stats_test.cpp` or `st20/stats_test.cpp`.

**Add a format or a pacing way.** Write its jobs, a const table, a one-line level that passes the table to the run function, and a variant that calls the level. Add a case to the selector: `tv_select_build_burst()`, `rv_select_handle_burst()` or `st_video_trs_select_pacing_burst()`.
Set up what its jobs need at attach, in the session file, and add its public functions in the API file. Copy the st20 pattern and make it simpler; do not invent a new shape. Audio and ancillary do not have this shape yet, and the knowledge base says what giving it to them would take ([Audio and ancillary today](../../.github/copilot-docs/mtl-knowledge-base.md#audio-and-ancillary-today)).

### 15. An optional feature from end to end: IPMX

**IPMX** is a set of rules on top of ST 2110, made for professional AV (VSF TR-10). An application turns it on with `ST20_TX_FLAG_IPMX` and `ST20_RX_FLAG_IPMX`. This chapter shows where such a feature meets the session, and what it costs a session that does not use it.
What IPMX offers an application is in the [IPMX guide](../IPMX/IPMX.md).

For the session code IPMX is mainly one thing: a **Sender Report**. **RTCP** is the control protocol that goes with RTP (RFC 3550), and a Sender Report is one of its packets. It says which RTP timestamp belongs to which PTP time, how many packets were sent, and what the video format is.
The sender sends one before each frame, on each port, to the UDP port after the video's. A frame that finds no free mbuf for its report goes without one.

![The transmitter takes packet 0 out of the ring, builds the report and sends it right before packet 0, on RL behind the pads; the receiver reads the reports from a queue of their own](../png/video_session/ipmx.svg)

**The layers.** Each layer knows only the ones below it. To follow the flow, read the session and the names it calls. Go one layer down only for the part you need.

![Four layers: the session says when, ipmx_sr keeps the life of a report, ipmx_desc says what the stream says about itself, and the lowest files know only octets and text](../png/video_session/ipmx_layers.svg)

- `ipmx_sr_tx_frame_start()` reads as its own summary: drop a report still waiting, refresh the description if this is the first port to start the frame, build the new report.
- The lowest files take plain values and return octets or text. So their tests need no session, and another kind of media can use them.
- The receiving side has no description to keep: `ipmx_sr_rx.c` calls `ipmx_rtcp_parse()` itself.

**Sending the report.** The report must leave between two frames and say how many packets have left by then. The builder works up to 2 ms ahead, so it does not know. The transmitter does:

1. When it takes a frame's packet 0 out of the ring, `ipmx_sr_tx_frame_start()` builds the report and leaves it in `s->ipmx_sr_pending[port]`. A report still there belongs to a frame whose packet 0 never left, because the link went down or the queue failed: it is freed and counted as dropped.
2. Each xmit of video packets first asks `ipmx_sr_tx_pending_get()` for a report that goes before them. It gets one only when a report waits and the first packet is packet 0 of that frame. Only now are the counts written, from the port's statistics. With TSN the report also takes packet 0's launch time.
3. `ipmx_sr_tx_pending_done()` is told whether the NIC took the report. If it did, the pointer is cleared. If not, the report stays, and packet 0 waits behind it for the next visit.

On an RL port the NIC times the report as it times the pads. So the pads end earlier by the time the report takes (`ipmx_sr_tx_rl_lead_ns()`), and packet 0 keeps its target. Without planned pads packet 0 can leave late by that time.

**Reading the reports.** Attach gives each RX port a second receive queue, for the UDP port after the video's (`ipmx_sr_rx_queue_get()`). `rv_ipmx_sr_poll()` reads it at the end of each visit. A report that is malformed, or that names another stream than the video, is only counted. The last good one of each port is kept for the application, `ipmx_st20_rx_get_sr_info()`.
A session with `ST20_RX_FLAG_DATA_PATH_ONLY`, whose application steers the packets itself, reads no reports.
The video never waits for a report, and a stream without reports is received as usual.

**The other places.** Create, and a change of the destination or the source, refuse what IPMX does not allow (`ipmx_validate.c`). Attach marks the video packets for IPMX in their IP header. For st22, the compressed format JPEG XS, it also describes the stream (`ipmx_jxs_boxes_fill()`), and the frame begin checks each frame's header (`tv_st22_frame_check_ipmx()`).
The timing parser, if it is on, also judges the packets by the IPMX limits (`ipmx_vrx.c`). The statistics log the reports.

**What a session without IPMX pays.** The more often a place runs, the cheaper its test must be:

| Runs | Test |
|---|---|
| at create, once a frame, once a statistics period | any test, such as `ops.flags & ST20_TX_FLAG_IPMX` |
| every visit, burst or packet | one pointer that is NULL without IPMX: `s->ipmx_sr_pending[port]`, `s->ipmx_sr`, and `tp->ipmx_vrx` in the timing parser |

**What to copy, and what not.** An optional feature of a video session can follow the same steps: its code in files of its own, its state behind a pointer that attach sets and uninit frees, and one call at each place where it acts.
Sending a packet of its own is the expensive part. IPMX has to do it in all three xmits that can carry packet 0: `video_trs_xmit_up()`, `video_trs_rl_xmit()` and `video_trs_rl_xmit_tail()`.
A new kind of media is not an optional feature: it is a session of its own. Audio and ancillary send one packet at a time and in order, so a report there needs no waiting pointer. What they can share with video is the lowest layer, `ipmx_rtcp.c` above all, not the way the report is sent.

Terms and the chapter that defines each: active time 3, bitmap 10, builder 5, bulk 5, burst 9, control plane 4, data path 4, data-path file 13, DPDK 4, dummy 5, epoch 3, format 6, frame 1, frame begin and frame end 6, frame buffer 1, header template 2, inflight 5, IPMX 15, job 6, kind 6, level 6, manager 4, mbuf 4, mempool 4, ops 1,
ops table 6, packet 0 2, packet index 2, pacing 3, pacing way 6 and 8, pipeline API 1, primary and redundant port 11, PTP 3, quota 12, RL pacing 8, RTCP 15, RTP 2, run function 6, RX session 1, scheduler 4, selector 6, Sender Report 15, slot 10, target 3, tasklet 4, transmitter 5, TRoffset 3, Trs 3, TSC 3, TX session 1, variant 6, video session 1, visit 4.
