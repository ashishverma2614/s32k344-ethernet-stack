/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Tcp.h
 * \brief   Transmission Control Protocol, RFC 9293.
 *
 * \details
 * A complete host TCP for a bare-metal system with no allocator. Every
 * connection owns two static byte rings; the send ring is the
 * retransmission queue and the receive ring's free space is the advertised
 * window. There is no per-segment allocation anywhere.
 *
 * \section eth_tcp_has What is implemented
 *
 *  - All eleven states: active and passive open, active and passive close,
 *    simultaneous open and close, TIME-WAIT held for 2·MSL.
 *  - Retransmission with the RFC 6298 estimator (SRTT, RTTVAR, RTO), Karn's
 *    rule, exponential backoff, and abandonment after a bounded number of
 *    attempts.
 *  - A sliding send window bounded by the smaller of the congestion window
 *    and the peer's advertised window.
 *  - Slow start, congestion avoidance, fast retransmit and fast recovery
 *    (RFC 5681).
 *  - A receive window that is the free space in the receive ring, with
 *    window updates and receiver-side silly-window avoidance.
 *  - Zero-window probing with a backing-off persist timer.
 *  - One out-of-order segment held for reassembly, which covers the single
 *    loss that is nearly every loss.
 *  - The MSS option, sent and parsed. Nagle's algorithm, per connection.
 *  - A fixed pool of connections and listeners.
 *
 * \section eth_tcp_not What is deliberately absent
 *
 *  - **Delayed acknowledgements.** Every data segment is acknowledged at
 *    once. RFC 9293 says a receiver SHOULD delay (SHLD-18) and MUST NOT
 *    delay beyond half a second; immediate is within that, and it removes
 *    the Nagle-against-delayed-ACK stall from this side entirely.
 *  - **Window scaling, SACK, timestamps.** The receive ring is under 64 KB
 *    so the window field never needs scaling; at 100 Mbit/s the sequence
 *    space takes minutes to wrap, so PAWS has nothing to protect. All
 *    three degrade cleanly when unanswered.
 *  - **The urgent pointer.** MUST-30 and MUST-31 on paper; unused by
 *    anything modern. The field is read past and never acted on.
 *  - **Unpredictable ISNs.** RFC 6528's secrecy needs an entropy source
 *    this board does not have. The ISN clock meets MUST-8 - unique across
 *    a segment lifetime - and nothing more. Do not expose this stack to a
 *    hostile segment.
 *  - **Keepalive.** An idle connection stays up indefinitely, which RFC
 *    9293 prefers.
 *
 * \section eth_tcp_pull Data is pulled, not pushed
 *
 * Received data waits in the connection's receive ring until the
 * application reads it with Eth_Tcp_Recv(). The application is told there
 * is something to read (ETH_TCP_EVENT_DATA) and drains at its own pace;
 * what it has not drained is exactly what the peer is told it may not yet
 * send. That is what makes the advertised window true. Nothing handed to
 * the application is borrowed - Eth_Tcp_Recv() copies into the caller's
 * buffer.
 *
 * \defgroup eth_tcp TCP
 * \{
 */
#ifndef ETH_TCP_H
#define ETH_TCP_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"

#if (ETH_CFG_ENABLE_TCP != 0)

#if (ETH_CFG_ENABLE_ARP == 0)
#error "ETH_CFG_ENABLE_TCP needs ETH_CFG_ENABLE_ARP: an active open must \
resolve the peer before its SYN can be sent. Enable ARP, or disable TCP."
#endif

#if (ETH_CFG_ENABLE_RX_INTERRUPT == 0)
#error "ETH_CFG_ENABLE_TCP needs ETH_CFG_ENABLE_RX_INTERRUPT: every TCP timer \
runs on Eth_Port_GetTimeMs(), and this port provides a time base only in \
interrupt mode. Enable interrupt mode, or disable TCP."
#endif

/* ====================================================================== */
/* Wire format - RFC 9293 section 3.1                                     */
/* ====================================================================== */

/** \brief Source port, 2 octets. */
#define ETH_TCP_OFF_SRC_PORT    (0U)
/** \brief Destination port, 2 octets. */
#define ETH_TCP_OFF_DST_PORT    (2U)
/** \brief Sequence number, 4 octets. */
#define ETH_TCP_OFF_SEQ         (4U)
/** \brief Acknowledgement number, 4 octets; meaningful only with ACK set. */
#define ETH_TCP_OFF_ACK         (8U)
/**
 * \brief Data offset, high nibble: header length in 32-BIT WORDS, not
 *        octets. Below 5 is malformed and rejected before use.
 */
#define ETH_TCP_OFF_DOFF        (12U)
/** \brief Control flags, one octet. */
#define ETH_TCP_OFF_FLAGS       (13U)
/** \brief Window the sender offers, 2 octets, unscaled. */
#define ETH_TCP_OFF_WINDOW      (14U)
/** \brief Checksum, 2 octets. Never optional for TCP. */
#define ETH_TCP_OFF_CHECKSUM    (16U)
/** \brief Urgent pointer, 2 octets. Read past, never used. */
#define ETH_TCP_OFF_URGENT      (18U)
/** \brief First option octet, when the data offset exceeds 5. */
#define ETH_TCP_OFF_OPTIONS     (20U)

/** \brief Header length with no options: data offset 5. */
#define ETH_TCP_HDR_MIN_LEN     (20U)
/** \brief Header length with the option area full: data offset 15. */
#define ETH_TCP_HDR_MAX_LEN     (60U)
/** \brief Smallest legal data offset, in words. */
#define ETH_TCP_DOFF_MIN        (5U)
/** \brief Octets per data-offset unit. */
#define ETH_TCP_DOFF_UNIT       (4U)
/** \brief Shift bringing the data offset nibble down to a word count. */
#define ETH_TCP_DOFF_SHIFT      (4U)

/**
 * \brief Control flag bits, as they sit in the flags octet. Always tested by
 *        mask - a Windows SYN carries ECE as well.
 * \{
 */
#define ETH_TCP_FLAG_FIN        (0x01U)
#define ETH_TCP_FLAG_SYN        (0x02U)
#define ETH_TCP_FLAG_RST        (0x04U)
#define ETH_TCP_FLAG_PSH        (0x08U)
#define ETH_TCP_FLAG_ACK        (0x10U)
#define ETH_TCP_FLAG_URG        (0x20U)
/** \} */

/** \brief Option kind: end of option list. */
#define ETH_TCP_OPT_EOL         (0U)
/** \brief Option kind: no-operation, one octet, used for alignment. */
#define ETH_TCP_OPT_NOP         (1U)
/** \brief Option kind: maximum segment size, four octets, SYN only. */
#define ETH_TCP_OPT_MSS         (2U)
/** \brief Length of a well-formed MSS option. */
#define ETH_TCP_OPT_MSS_LEN     (4U)
/**
 * \brief Send MSS assumed when the peer's SYN carries no MSS option.
 *        RFC 9293 MUST-15.
 */
#define ETH_TCP_DEFAULT_MSS     (536U)

/* ====================================================================== */
/* Interface types                                                         */
/* ====================================================================== */

/**
 * \brief A connection handle: an index into the fixed pool.
 *
 * \details
 * Handles are reused. A handle whose connection has closed will name
 * whichever connection next occupies that slot, so an application must
 * forget a handle when it sees ETH_TCP_EVENT_CLOSED or
 * ETH_TCP_EVENT_ABORTED for it.
 */
typedef uint8_t Eth_Tcp_ConnType;

/** \brief The handle that names no connection. */
#define ETH_TCP_CONN_NONE       (0xFFU)

/**
 * \brief The eleven states of RFC 9293 Figure 5, in its order.
 */
typedef enum
{
    ETH_TCP_CLOSED = 0,     /**< No connection.                              */
    ETH_TCP_LISTEN,         /**< (Listener only; a connection never holds it.)*/
    ETH_TCP_SYN_SENT,       /**< Active open: SYN sent, awaiting SYN-ACK.     */
    ETH_TCP_SYN_RECEIVED,   /**< SYN-ACK sent, awaiting the peer's ACK.       */
    ETH_TCP_ESTABLISHED,    /**< Data flows both ways.                        */
    ETH_TCP_FIN_WAIT_1,     /**< We closed; awaiting ACK of our FIN.          */
    ETH_TCP_FIN_WAIT_2,     /**< Our FIN acknowledged; awaiting the peer's.   */
    ETH_TCP_CLOSE_WAIT,     /**< Peer closed; we may still send, then close.  */
    ETH_TCP_CLOSING,        /**< Both sent FIN; awaiting ACK of ours.         */
    ETH_TCP_LAST_ACK,       /**< Peer closed first; our FIN sent; awaiting ACK.*/
    ETH_TCP_TIME_WAIT       /**< Closed; held 2·MSL against late duplicates.  */
} Eth_Tcp_StateType;

/**
 * \brief Events delivered to a connection's callback.
 */
typedef enum
{
    ETH_TCP_EVENT_ACCEPTED = 0,     /**< A listener produced this connection;
                                         it is ESTABLISHED.                  */
    ETH_TCP_EVENT_CONNECTED,        /**< An active open completed.           */
    ETH_TCP_EVENT_CONNECT_FAILED,   /**< An active open was refused or timed
                                         out; the handle is already freed.   */
    ETH_TCP_EVENT_DATA,             /**< Something to Eth_Tcp_Recv().        */
    ETH_TCP_EVENT_SENT,             /**< Send-ring space was freed by an ACK;
                                         a blocked Eth_Tcp_Send() may retry. */
    ETH_TCP_EVENT_PEER_CLOSED,      /**< The peer's FIN was received. Drain
                                         the receive ring, send what remains,
                                         then Eth_Tcp_Close().               */
    ETH_TCP_EVENT_CLOSED,           /**< Fully closed; the handle is freed.  */
    ETH_TCP_EVENT_ABORTED           /**< Reset by the peer, a retransmission
                                         limit, or link loss; handle freed.  */
} Eth_Tcp_EventType;

/**
 * \brief Callback for connection events.
 *
 * \param[in] conn  The connection.
 * \param[in] event What happened.
 *
 * \note Runs in thread context inside Eth_MainFunction(). May call any
 *       Eth_Tcp_* function, including on \p conn. Must not block: the
 *       receive ring of every OTHER connection is not being drained while
 *       this runs.
 */
typedef void (*Eth_Tcp_EventCallbackType)(Eth_Tcp_ConnType  conn,
                                          Eth_Tcp_EventType event);

/**
 * \brief Live parameters of one connection, for the debugger.
 */
typedef struct
{
    Eth_Tcp_StateType state;
    Eth_Ipv4AddrType  remoteIp;
    uint16_t          remotePort;
    uint16_t          localPort;
    uint32_t          sndUna;       /**< Oldest unacknowledged octet.        */
    uint32_t          sndNxt;       /**< Next octet to send.                 */
    uint32_t          sndWnd;       /**< Peer's advertised window.           */
    uint32_t          cwnd;         /**< Congestion window, octets.          */
    uint32_t          ssthresh;     /**< Slow-start threshold, octets.       */
    uint32_t          rcvNxt;       /**< Next octet expected.                */
    uint32_t          rcvWnd;       /**< Window last advertised.             */
    uint32_t          srttMs;       /**< Smoothed round-trip time.           */
    uint32_t          rttvarMs;     /**< Round-trip variance.                */
    uint32_t          rtoMs;        /**< Current retransmission timeout.     */
    uint32_t          sndMss;       /**< Segment size in use to the peer.    */
    uint16_t          sndQueued;    /**< Octets in the send ring.            */
    uint16_t          rcvQueued;    /**< Octets in the receive ring.         */
    uint8_t           retries;      /**< Consecutive retransmissions.        */
    bool              nagle;
} Eth_Tcp_ConnInfoType;

/**
 * \brief Module-wide counters.
 *
 * \details
 * The retransmission and reassembly counters are the ones to read after a
 * loss test: on a clean cable they stay at zero, and under injected loss
 * they must not.
 */
typedef struct
{
    uint32_t rxSegments;        /**< Well-formed segments delivered here.    */
    uint32_t rxBadSum;          /**< Checksum failures. Non-zero on a clean
                                     cable means the pseudo-header is wrong. */
    uint32_t rxBadHeader;       /**< Data offset below 5 or past the payload.*/
    uint32_t rxOutOfWindow;     /**< Unacceptable sequence; ACK repeated.    */
    uint32_t rxOooHeld;         /**< Out-of-order segments kept for later.   */
    uint32_t rxOooDropped;      /**< Out-of-order segments there was no slot
                                     for; the peer will resend them.         */
    uint32_t rxOooMerged;       /**< Held segments that later joined the
                                     stream.                                 */
    uint32_t rxTrimmed;         /**< Octets discarded as already received.   */
    uint32_t rxDataOctets;      /**< Octets placed in receive rings.         */
    uint32_t rxRingFull;        /**< Octets refused because the receive ring
                                     was full - should be 0 if the window is
                                     honest; the peer should never send them.*/
    uint32_t txSegments;        /**< Segments emitted, all kinds.            */
    uint32_t txDataOctets;      /**< Payload octets emitted, first time.     */
    uint32_t txFailed;          /**< Emissions the MAC refused.              */
    uint32_t retransmits;       /**< Segments re-emitted on RTO.             */
    uint32_t fastRetransmits;   /**< Segments re-emitted on 3 duplicate ACKs.*/
    uint32_t rtoBackoffs;       /**< RTO expiries that doubled the timer.    */
    uint32_t dupAcksRx;         /**< Duplicate ACKs received.                */
    uint32_t dupAcksTx;         /**< Duplicate ACKs sent (for OOO arrivals). */
    uint32_t persistProbes;     /**< Zero-window probes sent.                */
    uint32_t windowUpdates;     /**< Window-update ACKs sent.                */
    uint32_t synAckResent;      /**< SYN-ACKs re-sent to a retransmitted SYN.*/
    uint32_t rstSent;           /**< Resets sent, all causes.                */
    uint32_t rstRx;             /**< Resets accepted.                        */
    uint32_t challengeAcks;   /**< RSTs and SYNs answered with an ACK instead of acted on (RFC 5961). */
    uint32_t refusedBusy;       /**< SYNs refused for want of a free block.  */
    uint32_t accepted;          /**< Passive opens completed.                */
    uint32_t connected;         /**< Active opens completed.                 */
    uint32_t connectFailed;     /**< Active opens abandoned.                 */
    uint32_t closedClean;       /**< Connections that reached CLOSED via FIN.*/
    uint32_t aborted;           /**< Connections ended by reset or timeout.  */
    uint32_t timeWaitExpired;   /**< Blocks freed by the 2·MSL timer.        */
    uint32_t linkDrops;         /**< Connections dropped for link loss.      */
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
    uint32_t testDroppedTx;     /**< Segments the injector discarded on send.*/
    uint32_t testDroppedRx;     /**< Segments the injector discarded on
                                     receive.                                */
#endif
} Eth_Tcp_StatsType;

/* ====================================================================== */
/* Interface                                                               */
/* ====================================================================== */

/**
 * \brief Reset every connection and listener. Called from Eth_Net_Init().
 */
void Eth_Tcp_Init(void);

/**
 * \brief Accept connections on \p port.
 *
 * \param[in] port     Port to listen on, 1 to 65535.
 * \param[in] callback Receives every event for every connection this
 *                     listener produces. Must not be NULL.
 *
 * \retval ETH_OK          Listening.
 * \retval ETH_E_PARAM     \p port is 0 or \p callback is NULL.
 * \retval ETH_E_STATE     \p port is already being listened on.
 * \retval ETH_E_NO_BUFFER No listener slot free; raise
 *                         ETH_CFG_TCP_MAX_LISTENERS.
 */
Eth_ReturnType Eth_Tcp_Listen(uint16_t port, Eth_Tcp_EventCallbackType callback);

/**
 * \brief Stop accepting on \p port. Existing connections are unaffected.
 *
 * \retval ETH_OK      Stopped.
 * \retval ETH_E_PARAM Not listening on \p port.
 */
Eth_ReturnType Eth_Tcp_Unlisten(uint16_t port);

/**
 * \brief Open a connection to \p ip : \p port.
 *
 * \param[in]  ip       Peer, host order. Must be on the configured subnet;
 *                      there is no gateway.
 * \param[in]  port     Peer port, 1 to 65535.
 * \param[in]  callback Receives this connection's events. Must not be NULL.
 * \param[out] conn     The handle, valid on ETH_OK. Not NULL.
 *
 * \retval ETH_OK          SYN sent; ETH_TCP_EVENT_CONNECTED or
 *                         ETH_TCP_EVENT_CONNECT_FAILED will follow.
 * \retval ETH_E_PARAM     A bad argument, or \p ip off-subnet.
 * \retval ETH_E_NO_BUFFER Every connection block is in use.
 * \retval ETH_E_NO_DATA   ARP has no entry for \p ip. A request has been
 *                         sent; nothing was allocated. Retry shortly.
 *
 * \note Unlike UDP, this does not fail permanently on an ARP miss - it
 *       fails softly and can be retried without cost, because until the
 *       SYN goes out there is no connection to lose.
 */
Eth_ReturnType Eth_Tcp_Connect(Eth_Ipv4AddrType          ip,
                               uint16_t                  port,
                               Eth_Tcp_EventCallbackType callback,
                               Eth_Tcp_ConnType         *conn);

/**
 * \brief Queue octets for transmission.
 *
 * \param[in]  conn   The connection.
 * \param[in]  data   Octets to send. NULL only with \p length 0.
 * \param[in]  length Octets offered.
 * \param[out] queued Octets actually taken, 0 to \p length. May be NULL.
 *
 * \retval ETH_OK          Some or all queued; see \p queued. Zero taken is
 *                         still ETH_OK - the ring is full, and
 *                         ETH_TCP_EVENT_SENT will say when there is room.
 * \retval ETH_E_STATE     The connection cannot send: not ESTABLISHED or
 *                         CLOSE-WAIT, or Eth_Tcp_Close() already called.
 * \retval ETH_E_PARAM     Bad handle, or NULL with non-zero length.
 *
 * \details
 * The octets are COPIED into the connection's send ring, so the caller's
 * buffer is free the moment this returns. They leave the ring only when
 * the peer has acknowledged them, however many times that takes.
 */
Eth_ReturnType Eth_Tcp_Send(Eth_Tcp_ConnType conn,
                            const uint8_t   *data,
                            uint16_t         length,
                            uint16_t        *queued);

/**
 * \brief Read octets the peer has sent.
 *
 * \param[in]  conn   The connection.
 * \param[out] buffer Where to copy them. Not NULL unless \p length is 0.
 * \param[in]  length Room in \p buffer.
 * \param[out] got    Octets copied, 0 to \p length. May be NULL.
 *
 * \retval ETH_OK      \p got octets copied; 0 means nothing waiting.
 * \retval ETH_E_PARAM Bad handle or NULL buffer.
 *
 * \details
 * Draining the ring is what enlarges the window the peer is offered, so an
 * application that reads promptly gets data faster. Reading is legal in
 * every state that can hold data, including CLOSE-WAIT after the peer's
 * FIN - the FIN marks the end of the stream, not the end of what is
 * already in the ring.
 */
Eth_ReturnType Eth_Tcp_Recv(Eth_Tcp_ConnType conn,
                            uint8_t         *buffer,
                            uint16_t         length,
                            uint16_t        *got);

/** \brief Octets Eth_Tcp_Send() would accept right now. 0 for a bad handle. */
uint16_t Eth_Tcp_SendFree(Eth_Tcp_ConnType conn);

/** \brief Octets Eth_Tcp_Recv() would return right now. 0 for a bad handle. */
uint16_t Eth_Tcp_RecvAvailable(Eth_Tcp_ConnType conn);

/**
 * \brief Close the connection once everything queued has been sent.
 *
 * \retval ETH_OK      A FIN will follow the queued data. From ESTABLISHED
 *                     this is an active close and the block will be held
 *                     in TIME-WAIT for 2·MSL after it completes; from
 *                     CLOSE-WAIT it is the second half of a passive close.
 *                     ETH_TCP_EVENT_CLOSED follows when done.
 * \retval ETH_E_STATE Already closing, or no connection.
 *
 * \note After this, Eth_Tcp_Send() is refused and Eth_Tcp_Recv() still
 *       works - the peer may still be sending.
 */
Eth_ReturnType Eth_Tcp_Close(Eth_Tcp_ConnType conn);

/**
 * \brief Reset the connection now and free the block.
 *
 * \retval ETH_OK      RST sent (best effort) and the handle is invalid.
 * \retval ETH_E_STATE No such connection.
 */
Eth_ReturnType Eth_Tcp_Abort(Eth_Tcp_ConnType conn);

/**
 * \brief Switch Nagle's algorithm off (or on) for one connection.
 *
 * \details
 * Nagle holds small writes back while earlier data is unacknowledged, so
 * that a stream of tiny writes becomes a few full segments. Right for bulk
 * data; wrong for a request-response protocol that sends a small message
 * and waits for the answer. Default on.
 */
Eth_ReturnType Eth_Tcp_SetNoDelay(Eth_Tcp_ConnType conn, bool noDelay);

/** \brief Current state; ETH_TCP_CLOSED for a bad handle. */
Eth_Tcp_StateType Eth_Tcp_GetState(Eth_Tcp_ConnType conn);

/**
 * \brief Snapshot a connection's live parameters.
 * \retval ETH_OK      Filled.
 * \retval ETH_E_PARAM Bad handle or NULL.
 */
Eth_ReturnType Eth_Tcp_GetInfo(Eth_Tcp_ConnType conn, Eth_Tcp_ConnInfoType *info);

/** \brief The module counters. Never NULL. */
const Eth_Tcp_StatsType *Eth_Tcp_GetStats(void);

/**
 * \brief Run every timer. Called from Eth_Net_MainFunction().
 *
 * \param[in] linkUp The PHY link state as the facade last saw it.
 *
 * \details
 * Retransmission, persist, TIME-WAIT and the connect timeout are all
 * driven from here, against Eth_Port_GetTimeMs(). Cheap when nothing is
 * due, so it may be called every main-loop pass.
 *
 * A link-down edge aborts every connection without a reset. RFC 9293
 * 3.9.2.2 says not to abort on transient link loss, and that is right for
 * a stack whose retransmissions will cover the gap; with the RTO ceiling
 * at sixty seconds and eight attempts, a drop of a few seconds is in fact
 * covered here too. The abort is for the link going down for good, so that
 * blocks are not held four minutes for a peer that has been unplugged.
 */
void Eth_Tcp_MainFunction(bool linkUp);

/**
 * \brief Handle a received TCP segment. Called by the IPv4 layer.
 *
 * \param[in] frame The Ethernet frame it arrived in.
 * \param[in] ip    Its parsed IPv4 header; \c payloadLength is the sole
 *                  length authority.
 *
 * \retval ETH_OK      Processed, or correctly discarded.
 * \retval ETH_E_PARAM Malformed and dropped.
 *
 * \note Not for applications.
 */
Eth_ReturnType Eth_Tcp_HandleSegment(const Eth_Net_FrameType   *frame,
                                     const Eth_Ipv4_HeaderType *ip);

#if (ETH_CFG_TCP_TEST_HOOKS != 0)

/**
 * \brief Arm the loss injector.
 *
 * \param[in] txModulo Discard every Nth segment carrying data or a control
 *                     bit on the way out. 0 disarms.
 * \param[in] rxModulo Discard every Nth well-formed segment on the way in.
 *                     0 disarms.
 *
 * \details
 * The board's own answer to a bench that never loses anything. With a real
 * Windows stack at the far end, this exercises retransmission, duplicate
 * ACKs, reassembly and backoff against a peer that has been doing TCP for
 * thirty years. Counted in the stats so a test can prove loss occurred.
 */
void Eth_Tcp_TestSetDrop(uint16_t txModulo, uint16_t rxModulo);

/**
 * \brief Advance the clock TCP sees, without waiting.
 *
 * \param[in] deltaMs Milliseconds to add to every subsequent time reading.
 *
 * \details
 * For the self test, so that a retransmission timeout can be provoked in
 * microseconds rather than seconds. Cumulative. The application's own time
 * is unaffected.
 */
void Eth_Tcp_TestAdvanceClock(uint32_t deltaMs);

/** \brief Segments the trace ring remembers. */
#define ETH_TCP_TRACE_DEPTH     (32U)

/**
 * \brief One segment as it crossed the wire, for a test to read back.
 *
 * \details
 * Recorded for every segment received (after the checksum, before any
 * processing) and every segment transmitted. With no capture tool on the
 * host this is the wire. \c state is the connection's state when a
 * received segment arrived, ETH_TCP_CLOSED when there was none, and is
 * not recorded for transmissions.
 */
typedef struct
{
    uint32_t timeMs;    /**< Eth_Port_GetTimeMs() at the event.        */
    uint32_t seq;
    uint32_t ack;
    uint16_t wnd;
    uint16_t len;       /**< Payload octets.                            */
    uint16_t port;      /**< The remote port.                           */
    uint8_t  flags;
    uint8_t  tx;        /**< 1 sent, 0 received.                        */
    uint8_t  state;
} Eth_Tcp_TraceType;

/**
 * \brief Read one entry of the trace ring.
 * \param[in]  back 0 for the newest entry, 1 for the one before, and so on.
 * \param[out] out  Where to copy it.
 * \return true if an entry that old exists.
 */
bool Eth_Tcp_TestGetTrace(uint32_t back, Eth_Tcp_TraceType *out);

#endif /* ETH_CFG_TCP_TEST_HOOKS */

#if (ETH_CFG_TCP_SELFTEST != 0)

/**
 * \brief The conformance cases of the design document, on the board.
 *
 * \param[out] failedCase First failing case, or 0. May be NULL.
 *
 * \retval ETH_OK         All passed.
 * \retval ETH_E_HARDWARE A case failed; see \p failedCase and the numbered
 *                        cases in Eth_Tcp.c.
 * \retval ETH_E_STATE    Connections or listeners already exist; the test
 *                        needs the whole pool and did not run.
 *
 * \details
 * Needs no cable and no peer. The emitter is switched to capture mode so
 * every segment the stack would have sent is inspected, and the clock is
 * injected so timers fire on demand. Restores the module to its initial
 * state on every path.
 */
Eth_ReturnType Eth_Tcp_SelfTest(uint32_t *failedCase);

#endif /* ETH_CFG_TCP_SELFTEST */

#endif /* ETH_CFG_ENABLE_TCP */

/** \} */ /* end of group eth_tcp */

#endif /* ETH_TCP_H */
