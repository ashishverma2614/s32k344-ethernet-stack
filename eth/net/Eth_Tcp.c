/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Tcp.c
 * \brief   Transmission Control Protocol, RFC 9293, with RFC 6298 and 5681.
 *
 * \details
 * Organised as the RFC is. Segment arrival goes through a dispatch that
 * finds the connection, then - for a synchronised connection - the eight
 * numbered steps of section 3.10.7.4 in their published order, each as a
 * function returning CONTINUE or DONE. Sending goes through one output
 * routine that cuts segments from the send ring under the window; the
 * retransmission timer re-reads the same ring at SND.UNA. Nothing is
 * allocated, nothing is copied twice.
 *
 * \addtogroup eth_tcp
 * \{
 */

#include <stddef.h>

#include "Eth_Tcp.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"
#include "Eth_Arp.h"
#include "Eth_Port.h"

#if (ETH_CFG_ENABLE_TCP != 0)

/* ====================================================================== */
/* Constants                                                               */
/* ====================================================================== */

/** \brief IPv4 protocol number for TCP. */
#define ETH_TCP_PROTOCOL            (6U)

/**
 * \brief ISN clock: millisecond ticks to 4-microsecond units, RFC 9293
 *        3.4.1. Wraps every 4.77 hours, far beyond the segment lifetime.
 */
#define ETH_TCP_ISN_PER_MS          (250UL)

/** \brief Per-connection ISN stride: odd, large, a spread not a secret. */
#define ETH_TCP_ISN_STRIDE          (0x9E3779B9UL)

/** \brief Half the sequence space. */
#define ETH_TCP_SEQ_HALF            (0x80000000UL)

/** \brief Largest window the unscaled 16-bit field can carry. */
#define ETH_TCP_WINDOW_MAX          (65535UL)

/** \brief Duplicate ACKs that trigger fast retransmit, RFC 5681 3.2. */
#define ETH_TCP_DUP_ACK_THRESHOLD   (3U)

/** \brief Clock granularity G for the RTO computation, milliseconds. */
#define ETH_TCP_RTO_GRANULARITY_MS  (1UL)

/** \brief Octets a zero-window probe carries. */
#define ETH_TCP_PROBE_LEN           (1U)

/** \brief Header length when the MSS option is present. */
#define ETH_TCP_HDR_WITH_MSS_LEN    (24U)

/** \brief Largest segment emitted: header, MSS option, one MSS of data. */
#define ETH_TCP_EMIT_MAX            (ETH_TCP_HDR_WITH_MSS_LEN + ETH_CFG_TCP_MSS)

/* ====================================================================== */
/* Sequence arithmetic - the only comparators in this file                 */
/* ====================================================================== */

/**
 * \brief Is \p a before \p b in the wrapping sequence space?
 *
 * \details
 * Unsigned throughout, so no cast of a composite expression to a signed
 * type: the subtraction wraps by definition (C11 6.2.5p9), and "a is
 * before b" is "the distance from b to a lies in the upper half of the
 * space". Meaningful only for values within 2^31 of each other, which
 * every quantity here is. Everything else derives from this one.
 */
static bool Eth_Tcp_SeqLt(uint32_t a, uint32_t b)
{
    return ((uint32_t)(a - b) >= ETH_TCP_SEQ_HALF);
}

/** \brief \p a at or after \p b. */
static bool Eth_Tcp_SeqGeq(uint32_t a, uint32_t b)
{
    return !Eth_Tcp_SeqLt(a, b);
}

/** \brief \p a strictly after \p b. */
static bool Eth_Tcp_SeqGt(uint32_t a, uint32_t b)
{
    return Eth_Tcp_SeqLt(b, a);
}

/**
 * \brief Is \p seq in [\p left, \p left + \p len)?
 *
 * \details
 * One subtraction, so an attacker-chosen value 2^31 away cannot satisfy a
 * two-sided test. False for a zero-length range, as RFC 9293 Table 6 needs.
 */
static bool Eth_Tcp_SeqInRange(uint32_t seq, uint32_t left, uint32_t len)
{
    return ((uint32_t)(seq - left) < len);
}

/* ====================================================================== */
/* Byte rings                                                              */
/* ====================================================================== */

/**
 * \brief A circular byte buffer over a power-of-two backing store.
 *
 * \details
 * \c tail is where the consumer reads, \c head where the producer writes,
 * \c count the octets between them. Indices are masked, never compared, so
 * wrap costs nothing and the empty/full ambiguity of head == tail does not
 * arise.
 */
typedef struct
{
    uint8_t  *buf;
    uint16_t  mask;
    uint16_t  head;
    uint16_t  tail;
    uint16_t  count;
} Eth_Tcp_RingType;

static void Eth_Tcp_RingInit(Eth_Tcp_RingType *r, uint8_t *buf, uint16_t size)
{
    r->buf   = buf;
    r->mask  = (uint16_t)(size - 1U);
    r->head  = 0U;
    r->tail  = 0U;
    r->count = 0U;
}

static uint16_t Eth_Tcp_RingFree(const Eth_Tcp_RingType *r)
{
    return (uint16_t)((uint16_t)(r->mask + 1U) - r->count);
}

/** \brief Append up to \p len octets; returns how many fitted. */
static uint16_t Eth_Tcp_RingPut(Eth_Tcp_RingType *r, const uint8_t *data, uint16_t len)
{
    uint16_t room = Eth_Tcp_RingFree(r);
    uint16_t n    = (len < room) ? len : room;
    uint16_t i;

    for (i = 0U; i < n; i++)
    {
        r->buf[(uint16_t)(r->head + i) & r->mask] = data[i];
    }
    r->head  = (uint16_t)((uint16_t)(r->head + n) & r->mask);
    r->count = (uint16_t)(r->count + n);

    return n;
}

/** \brief Copy \p len octets from \p offset past the tail, without consuming. */
static void Eth_Tcp_RingPeek(const Eth_Tcp_RingType *r, uint16_t offset,
                             uint8_t *out, uint16_t len)
{
    uint16_t i;

    for (i = 0U; i < len; i++)
    {
        out[i] = r->buf[(uint16_t)(r->tail + offset + i) & r->mask];
    }
}

/** \brief Remove up to \p len octets from the tail; returns how many. */
static uint16_t Eth_Tcp_RingDrop(Eth_Tcp_RingType *r, uint16_t len)
{
    uint16_t n = (len < r->count) ? len : r->count;

    r->tail  = (uint16_t)((uint16_t)(r->tail + n) & r->mask);
    r->count = (uint16_t)(r->count - n);

    return n;
}

/** \brief Copy out and consume up to \p len octets; returns how many. */
static uint16_t Eth_Tcp_RingGet(Eth_Tcp_RingType *r, uint8_t *out, uint16_t len)
{
    uint16_t n = (len < r->count) ? len : r->count;

    Eth_Tcp_RingPeek(r, 0U, out, n);
    (void)Eth_Tcp_RingDrop(r, n);

    return n;
}

/* ====================================================================== */
/* State                                                                   */
/* ====================================================================== */

/**
 * \brief One connection.
 *
 * \details
 * Windows and sequence quantities are \c uint32_t even where the wire field
 * is 16 bits, so the arithmetic never mixes widths. SRTT and RTTVAR are
 * held scaled (×8 and ×4) as RFC 6298 and BSD do, so the estimator needs
 * no division.
 */
typedef struct
{
    Eth_Tcp_StateType         state;
    uint16_t                  localPort;
    uint16_t                  remotePort;
    Eth_Ipv4AddrType          remoteIp;
    Eth_MacAddrType           remoteMac;
    Eth_Tcp_EventCallbackType callback;

    /* Send sequence space, RFC 9293 3.3.1. */
    uint32_t                  iss;
    uint32_t                  sndUna;
    uint32_t                  sndNxt;
    uint32_t                  sndMax;      /**< Highest SND.NXT ever sent. */
    uint32_t                  sndWnd;
    uint32_t                  sndWl1;
    uint32_t                  sndWl2;
    uint32_t                  sndMss;
    Eth_Tcp_RingType          sndRing;     /**< [SND.UNA, SND.UNA + count) */
    bool                      finQueued;   /**< Close() called.            */
    bool                      finSent;     /**< FIN has consumed SND.NXT.  */
    bool                      noDelay;

    /* Congestion, RFC 5681. */
    uint32_t                  cwnd;
    uint32_t                  ssthresh;
    uint8_t                   dupAcks;
    bool                      inRecovery;
    uint32_t                  recover;     /**< SND.NXT at fast retransmit. */

    /* Round-trip estimation, RFC 6298. */
    uint32_t                  srtt8;       /**< SRTT × 8, ms.               */
    uint32_t                  rttvar4;     /**< RTTVAR × 4, ms.             */
    uint32_t                  rto;         /**< ms.                         */
    bool                      rttSampling;
    bool                      rttValid;    /**< SRTT/RTTVAR hold a sample. */
    uint32_t                  rttSeq;      /**< ACK of this ends the sample.*/
    uint32_t                  rttStartMs;
    bool                      rtoRunning;
    uint32_t                  rtoDeadline;
    uint8_t                   retries;

    /* Persist, RFC 9293 3.8.6.1. */
    bool                      persistRunning;
    uint32_t                  persistDeadline;
    uint32_t                  persistInterval;

    /* Receive sequence space. */
    uint32_t                  irs;
    uint32_t                  rcvNxt;
    uint32_t                  rcvWndAdv;   /**< Window last advertised.     */
    Eth_Tcp_RingType          rcvRing;
    bool                      oooValid;
    uint32_t                  oooSeq;
    uint16_t                  oooLen;

    /* Close. */
    uint32_t                  twDeadline;
    uint32_t                  lastRxMs;
} Eth_Tcp_TcbType;

/** \brief A listening port. */
typedef struct
{
    uint16_t                  port;        /**< 0 when free.                */
    Eth_Tcp_EventCallbackType callback;
} Eth_Tcp_ListenerType;

static Eth_Tcp_TcbType      Eth_Tcp_Conns[ETH_CFG_TCP_MAX_CONNS];
static Eth_Tcp_ListenerType Eth_Tcp_Listeners[ETH_CFG_TCP_MAX_LISTENERS];
static uint8_t              Eth_Tcp_SndPool[ETH_CFG_TCP_MAX_CONNS][ETH_CFG_TCP_SND_BUF];
static uint8_t              Eth_Tcp_RcvPool[ETH_CFG_TCP_MAX_CONNS][ETH_CFG_TCP_RCV_BUF];
static uint8_t              Eth_Tcp_OooPool[ETH_CFG_TCP_MAX_CONNS][ETH_CFG_TCP_MSS];
static Eth_Tcp_StatsType    Eth_TcpStats;
static uint32_t             Eth_Tcp_IsnSalt = 0UL;

/** \brief Ephemeral port for the next active open. */
static uint16_t             Eth_Tcp_NextPort = 49152U;

#if (ETH_CFG_TCP_TEST_HOOKS != 0) || (ETH_CFG_TCP_SELFTEST != 0)
/** \brief Added to the port clock: the self test and the hooks move time. */
static uint32_t Eth_Tcp_ClockOffset   = 0UL;
#endif
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
static uint16_t Eth_Tcp_DropTxModulo  = 0U;
static uint16_t Eth_Tcp_DropRxModulo  = 0U;
static uint32_t Eth_Tcp_DropTxCounter = 0UL;
static uint32_t Eth_Tcp_DropRxCounter = 0UL;

static Eth_Tcp_TraceType Eth_Tcp_Trace[ETH_TCP_TRACE_DEPTH];
static uint32_t          Eth_Tcp_TraceHead  = 0UL;
static uint32_t          Eth_Tcp_TraceCount = 0UL;

/** \brief Remember one segment. Never called while the self test captures. */
static void Eth_Tcp_TraceAdd(bool tx, uint16_t port, uint32_t seq, uint32_t ack,
                             uint8_t flags, uint32_t wnd, uint32_t len, uint8_t state)
{
    Eth_Tcp_TraceType *e = &Eth_Tcp_Trace[Eth_Tcp_TraceHead];

    e->timeMs = Eth_Port_GetTimeMs();
    e->seq    = seq;
    e->ack    = ack;
    e->wnd    = (uint16_t)((wnd > 65535UL) ? 65535UL : wnd);
    e->len    = (uint16_t)((len > 65535UL) ? 65535UL : len);
    e->port   = port;
    e->flags  = flags;
    e->tx     = tx ? 1U : 0U;
    e->state  = state;

    Eth_Tcp_TraceHead = (Eth_Tcp_TraceHead + 1UL) % (uint32_t)ETH_TCP_TRACE_DEPTH;
    if (Eth_Tcp_TraceCount < (uint32_t)ETH_TCP_TRACE_DEPTH)
    {
        Eth_Tcp_TraceCount++;
    }
}
#endif

#if (ETH_CFG_TCP_SELFTEST != 0)
static bool             Eth_Tcp_CaptureOn    = false;
static uint8_t          Eth_Tcp_Capture[ETH_TCP_EMIT_MAX];
static uint32_t         Eth_Tcp_CaptureLen   = 0UL;
static uint32_t         Eth_Tcp_CaptureCount = 0UL;
static Eth_Ipv4AddrType Eth_Tcp_CaptureDstIp = 0UL;
#endif

/**
 * \brief A received segment, parsed once, then read-only.
 *
 * \details
 * The only thing carried between processing steps. Every step re-reads the
 * connection, because the application callback may run in the middle and
 * send, close, or abort.
 */
typedef struct
{
    uint16_t          srcPort;
    uint16_t          dstPort;
    uint32_t          seq;
    uint32_t          ack;
    uint8_t           flags;
    uint32_t          wnd;
    const uint8_t    *data;
    uint32_t          dataLen;
    uint32_t          segLen;
    uint32_t          mss;        /**< From the option, 0 if absent.      */
    Eth_Ipv4AddrType  srcIp;
    Eth_MacAddrType   srcMac;
} Eth_Tcp_SegType;

typedef enum
{
    ETH_TCP_STEP_CONTINUE = 0,
    ETH_TCP_STEP_DONE
} Eth_Tcp_StepType;

/* ====================================================================== */
/* Time                                                                    */
/* ====================================================================== */

/** \brief Milliseconds, with the test offset applied. */
static uint32_t Eth_Tcp_Now(void)
{
#if (ETH_CFG_TCP_TEST_HOOKS != 0) || (ETH_CFG_TCP_SELFTEST != 0)
    return Eth_Port_GetTimeMs() + Eth_Tcp_ClockOffset;
#else
    return Eth_Port_GetTimeMs();
#endif
}

/** \brief Has \p deadline passed, allowing for wrap? */
static bool Eth_Tcp_Due(uint32_t now, uint32_t deadline)
{
    return ((uint32_t)(now - deadline) < ETH_TCP_SEQ_HALF);
}

/* ====================================================================== */
/* Handles                                                                 */
/* ====================================================================== */

static Eth_Tcp_TcbType *Eth_Tcp_Tcb(Eth_Tcp_ConnType conn)
{
    Eth_Tcp_TcbType *tcb = NULL;

    if ((uint32_t)conn < (uint32_t)ETH_CFG_TCP_MAX_CONNS)
    {
        if (Eth_Tcp_Conns[conn].state != ETH_TCP_CLOSED)
        {
            tcb = &Eth_Tcp_Conns[conn];
        }
    }

    return tcb;
}

static Eth_Tcp_ConnType Eth_Tcp_Handle(const Eth_Tcp_TcbType *tcb)
{
    return (Eth_Tcp_ConnType)(tcb - &Eth_Tcp_Conns[0]);
}

/** \brief Zero a block and give it its rings. State becomes CLOSED. */
static void Eth_Tcp_ResetTcb(Eth_Tcp_ConnType i)
{
    Eth_Tcp_TcbType *t = &Eth_Tcp_Conns[i];
    uint32_t k;

    t->state      = ETH_TCP_CLOSED;
    t->localPort  = 0U;
    t->remotePort = 0U;
    t->remoteIp   = 0UL;
    for (k = 0UL; k < (uint32_t)ETH_MAC_ADDR_LEN; k++)
    {
        t->remoteMac.octet[k] = 0U;
    }
    t->callback = NULL;
    t->iss = 0UL;
    t->sndUna = 0UL;
    t->sndNxt = 0UL;
    t->sndMax = 0UL;
    t->sndWnd = 0UL;
    t->sndWl1 = 0UL;
    t->sndWl2 = 0UL;
    t->sndMss = (uint32_t)ETH_TCP_DEFAULT_MSS;
    Eth_Tcp_RingInit(&t->sndRing, Eth_Tcp_SndPool[i], (uint16_t)ETH_CFG_TCP_SND_BUF);
    t->finQueued = false;
    t->finSent = false;
    t->noDelay = false;
    t->cwnd = 0UL;
    t->ssthresh = 0UL;
    t->dupAcks = 0U;
    t->inRecovery = false;
    t->recover = 0UL;
    t->srtt8 = 0UL;
    t->rttvar4 = 0UL;
    t->rto = (uint32_t)ETH_CFG_TCP_RTO_INITIAL_MS;
    t->rttSampling = false;
    t->rttValid = false;
    t->rttSeq = 0UL;
    t->rttStartMs = 0UL;
    t->rtoRunning = false;
    t->rtoDeadline = 0UL;
    t->retries = 0U;
    t->persistRunning = false;
    t->persistDeadline = 0UL;
    t->persistInterval = 0UL;
    t->irs = 0UL;
    t->rcvNxt = 0UL;
    t->rcvWndAdv = 0UL;
    Eth_Tcp_RingInit(&t->rcvRing, Eth_Tcp_RcvPool[i], (uint16_t)ETH_CFG_TCP_RCV_BUF);
    t->oooValid = false;
    t->oooSeq = 0UL;
    t->oooLen = 0U;
    t->twDeadline = 0UL;
    t->lastRxMs = 0UL;
}

static Eth_Tcp_TcbType *Eth_Tcp_AllocTcb(void)
{
    Eth_Tcp_TcbType *t = NULL;
    uint32_t i;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        if (Eth_Tcp_Conns[i].state == ETH_TCP_CLOSED)
        {
            Eth_Tcp_ResetTcb((Eth_Tcp_ConnType)i);
            t = &Eth_Tcp_Conns[i];
            break;
        }
    }

    return t;
}

static Eth_Tcp_TcbType *Eth_Tcp_FindByTuple(Eth_Ipv4AddrType ip, uint16_t rport, uint16_t lport)
{
    Eth_Tcp_TcbType *t = NULL;
    uint32_t i;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        if ((Eth_Tcp_Conns[i].state != ETH_TCP_CLOSED) &&
            (Eth_Tcp_Conns[i].remoteIp == ip) &&
            (Eth_Tcp_Conns[i].remotePort == rport) &&
            (Eth_Tcp_Conns[i].localPort == lport))
        {
            t = &Eth_Tcp_Conns[i];
            break;
        }
    }

    return t;
}

static Eth_Tcp_ListenerType *Eth_Tcp_FindListener(uint16_t port)
{
    Eth_Tcp_ListenerType *l = NULL;
    uint32_t i;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_LISTENERS; i++)
    {
        if (Eth_Tcp_Listeners[i].port == port)
        {
            l = &Eth_Tcp_Listeners[i];
            break;
        }
    }

    return l;
}

/** \brief Deliver an event; the callback may act on the connection. */
static void Eth_Tcp_Notify(Eth_Tcp_TcbType *t, Eth_Tcp_EventType ev)
{
    Eth_Tcp_EventCallbackType cb = t->callback;

    if (cb != NULL)
    {
        cb(Eth_Tcp_Handle(t), ev);
    }
}

/** \brief Tell the application, then give the block back. */
static void Eth_Tcp_Release(Eth_Tcp_TcbType *t, Eth_Tcp_EventType ev)
{
    Eth_Tcp_Notify(t, ev);
    Eth_Tcp_ResetTcb(Eth_Tcp_Handle(t));
}

/* ====================================================================== */
/* Window and congestion helpers                                           */
/* ====================================================================== */

/**
 * \brief The window to advertise: free ring space, with receiver-side
 *        silly-window avoidance.
 *
 * \details
 * RFC 9293 3.8.6.2.2: do not advertise an increase smaller than the lesser
 * of one MSS and half the buffer - a peer told "you may send 37 more
 * octets" will do exactly that, and a stream of tiny segments follows. A
 * small increase is held back until it grows; a decrease is always reported
 * at once, because the alternative is being sent data there is no room for.
 */
/** \brief min(MSS, RCV.BUFF/2): the smallest window change worth telling. */
static uint32_t Eth_Tcp_SwsThreshold(const Eth_Tcp_TcbType *t)
{
    uint32_t half = (uint32_t)ETH_CFG_TCP_RCV_BUF / 2UL;

    return (t->sndMss < half) ? t->sndMss : half;
}

static uint32_t Eth_Tcp_RcvWindow(const Eth_Tcp_TcbType *t)
{
    uint32_t free = (uint32_t)Eth_Tcp_RingFree(&t->rcvRing);
    uint32_t threshold = Eth_Tcp_SwsThreshold(t);
    uint32_t wnd;

    /* A segment held out of order is not in the ring yet, but it will be
     * the moment the gap closes; the window must not promise its space to
     * new data or the merge finds the ring short. */
    if (t->oooValid)
    {
        free = (free > (uint32_t)t->oooLen) ? (free - (uint32_t)t->oooLen) : 0UL;
    }

    if ((free > t->rcvWndAdv) && ((free - t->rcvWndAdv) < threshold) && (free < threshold))
    {
        wnd = t->rcvWndAdv;
    }
    else
    {
        wnd = free;
    }

    if (wnd > ETH_TCP_WINDOW_MAX)
    {
        wnd = ETH_TCP_WINDOW_MAX;
    }

    return wnd;
}

/** \brief Initial congestion window, RFC 5681 3.1. */
static uint32_t Eth_Tcp_InitialCwnd(uint32_t mss)
{
    uint32_t a = 4UL * mss;
    uint32_t b = 2UL * mss;
    uint32_t c = (b > 4380UL) ? b : 4380UL;

    return (a < c) ? a : c;
}

/** \brief Octets in flight. */
static uint32_t Eth_Tcp_FlightSize(const Eth_Tcp_TcbType *t)
{
    return t->sndNxt - t->sndUna;
}

/** \brief On loss: ssthresh from the flight size, RFC 5681 equation (4). */
static void Eth_Tcp_OnLoss(Eth_Tcp_TcbType *t)
{
    uint32_t half   = Eth_Tcp_FlightSize(t) / 2UL;
    uint32_t floor2 = 2UL * t->sndMss;

    t->ssthresh = (half > floor2) ? half : floor2;
}

/* ====================================================================== */
/* RTO estimation - RFC 6298                                               */
/* ====================================================================== */

static uint32_t Eth_Tcp_ClampRto(uint32_t rto)
{
    uint32_t r = rto;

    if (r < (uint32_t)ETH_CFG_TCP_RTO_MIN_MS)
    {
        r = (uint32_t)ETH_CFG_TCP_RTO_MIN_MS;
    }
    if (r > (uint32_t)ETH_CFG_TCP_RTO_MAX_MS)
    {
        r = (uint32_t)ETH_CFG_TCP_RTO_MAX_MS;
    }

    return r;
}

/**
 * \brief Fold one round-trip measurement into the estimator.
 *
 * \param[in] r Measured RTT, milliseconds.
 *
 * \details
 * RFC 6298 section 2, in the scaled fixed-point form BSD uses so that the
 * 1/8 and 1/4 gains are shifts:
 *   first sample:   SRTT = R, RTTVAR = R/2
 *   afterwards:     RTTVAR = 3/4·RTTVAR + 1/4·|SRTT − R|
 *                   SRTT   = 7/8·SRTT   + 1/8·R
 *   always:         RTO = SRTT + max(G, 4·RTTVAR), clamped.
 * With srtt8 = 8·SRTT and rttvar4 = 4·RTTVAR the update is
 *   rttvar4 += |R − srtt8/8| − rttvar4/4
 *   srtt8   += R − srtt8/8
 * and 4·RTTVAR is simply rttvar4.
 */
static void Eth_Tcp_RttSample(Eth_Tcp_TcbType *t, uint32_t r)
{
    uint32_t srtt;
    uint32_t delta;
    uint32_t k;

    if (!t->rttValid)
    {
        t->srtt8    = r << 3;
        t->rttvar4  = r << 1;
        t->rttValid = true;
    }
    else
    {
        srtt  = t->srtt8 >> 3;
        delta = (r > srtt) ? (r - srtt) : (srtt - r);
        t->rttvar4 = (t->rttvar4 - (t->rttvar4 >> 2)) + delta;
        t->srtt8   = (t->srtt8 - srtt) + r;
    }

    k = (t->rttvar4 > ETH_TCP_RTO_GRANULARITY_MS) ? t->rttvar4 : ETH_TCP_RTO_GRANULARITY_MS;
    t->rto = Eth_Tcp_ClampRto((t->srtt8 >> 3) + k);
}

static void Eth_Tcp_StartRto(Eth_Tcp_TcbType *t)
{
    t->rtoRunning  = true;
    t->rtoDeadline = Eth_Tcp_Now() + t->rto;
}

static void Eth_Tcp_StopRto(Eth_Tcp_TcbType *t)
{
    t->rtoRunning = false;
}

/* ====================================================================== */
/* Emission                                                                */
/* ====================================================================== */

/**
 * \brief Build and send one segment. Every transmission goes through here.
 *
 * \details
 * Built into a local first so that the capture path, the loss injector and
 * the real path share one construction: what the injector discards is
 * exactly what would have gone out. The MSS option is appended only on a
 * SYN.
 */
static Eth_ReturnType Eth_Tcp_Emit(const Eth_MacAddrType *dstMac,
                                   Eth_Ipv4AddrType       dstIp,
                                   uint16_t               srcPort,
                                   uint16_t               dstPort,
                                   uint32_t               seq,
                                   uint32_t               ack,
                                   uint8_t                flags,
                                   uint32_t               wnd,
                                   bool                   withMss,
                                   const uint8_t         *data,
                                   uint16_t               length)
{
    Eth_ReturnType   ret = ETH_OK;
    Eth_BufferType   buf;
    Eth_Ipv4AddrType srcIp = Eth_Net_GetIpAddress();
    uint8_t         *ipPayload;
    uint8_t         *tcp;
    uint16_t         room;
    uint16_t         ipHdr;
    uint16_t         hdrLen;
    uint16_t         tcpLen;
    uint16_t         sum;
    uint32_t         i;
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
    bool             consumes;
#endif
    bool             handled = false;
    uint8_t          local[ETH_TCP_EMIT_MAX];

    hdrLen = withMss ? (uint16_t)ETH_TCP_HDR_WITH_MSS_LEN : (uint16_t)ETH_TCP_HDR_MIN_LEN;
    tcpLen = (uint16_t)(hdrLen + length);

    Eth_Net_WriteBe16(&local[ETH_TCP_OFF_SRC_PORT], srcPort);
    Eth_Net_WriteBe16(&local[ETH_TCP_OFF_DST_PORT], dstPort);
    Eth_Net_WriteBe32(&local[ETH_TCP_OFF_SEQ], seq);
    Eth_Net_WriteBe32(&local[ETH_TCP_OFF_ACK],
                      ((flags & (uint8_t)ETH_TCP_FLAG_ACK) != 0U) ? ack : 0UL);
    local[ETH_TCP_OFF_DOFF]  = (uint8_t)((hdrLen / ETH_TCP_DOFF_UNIT) << ETH_TCP_DOFF_SHIFT);
    local[ETH_TCP_OFF_FLAGS] = flags;
    Eth_Net_WriteBe16(&local[ETH_TCP_OFF_WINDOW],
                      (uint16_t)((wnd > ETH_TCP_WINDOW_MAX) ? ETH_TCP_WINDOW_MAX : wnd));
    Eth_Net_WriteBe16(&local[ETH_TCP_OFF_CHECKSUM], 0U);
    Eth_Net_WriteBe16(&local[ETH_TCP_OFF_URGENT], 0U);

    if (withMss)
    {
        local[ETH_TCP_OFF_OPTIONS]      = (uint8_t)ETH_TCP_OPT_MSS;
        local[ETH_TCP_OFF_OPTIONS + 1U] = (uint8_t)ETH_TCP_OPT_MSS_LEN;
        Eth_Net_WriteBe16(&local[ETH_TCP_OFF_OPTIONS + 2U], (uint16_t)ETH_CFG_TCP_MSS);
    }

    for (i = 0UL; i < (uint32_t)length; i++)
    {
        local[(uint32_t)hdrLen + i] = data[i];
    }

    sum = Eth_Net_PseudoChecksum(srcIp, dstIp, (uint8_t)ETH_TCP_PROTOCOL, local, tcpLen);
    Eth_Net_WriteBe16(&local[ETH_TCP_OFF_CHECKSUM], sum);

#if (ETH_CFG_TCP_TEST_HOOKS != 0)
#if (ETH_CFG_TCP_SELFTEST != 0)
    if (!Eth_Tcp_CaptureOn)
#endif
    {
        Eth_Tcp_TraceAdd(true, dstPort, seq, ack, flags, wnd, length, (uint8_t)ETH_TCP_CLOSED);
    }
#endif

#if (ETH_CFG_TCP_SELFTEST != 0)
    if (Eth_Tcp_CaptureOn)
    {
        for (i = 0UL; i < (uint32_t)tcpLen; i++)
        {
            Eth_Tcp_Capture[i] = local[i];
        }
        Eth_Tcp_CaptureLen   = tcpLen;
        Eth_Tcp_CaptureDstIp = dstIp;
        Eth_Tcp_CaptureCount++;
        Eth_TcpStats.txSegments++;
        handled = true;
    }
#endif
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
    /* Only segments that consume sequence space are worth losing: a lost
     * bare ACK is invisible, a lost data segment or SYN or FIN is not. */
    consumes = (length > 0U) ||
               ((flags & (uint8_t)(ETH_TCP_FLAG_SYN | ETH_TCP_FLAG_FIN)) != 0U);
    if (!handled && consumes && (Eth_Tcp_DropTxModulo != 0U))
    {
        Eth_Tcp_DropTxCounter++;
        if ((Eth_Tcp_DropTxCounter % Eth_Tcp_DropTxModulo) == 0UL)
        {
            /* The injector: a fully built segment that never reaches the
             * MAC, reported as sent - which is what loss looks like. */
            Eth_TcpStats.testDroppedTx++;
            Eth_TcpStats.txSegments++;
            handled = true;
        }
    }
#endif
    if (!handled)
    {
        ret = Eth_Net_BeginFrame(&buf, dstMac, (uint16_t)ETH_ETHERTYPE_IPV4);

        if (ret == ETH_OK)
        {
            ipPayload = &buf.data[ETH_HDR_LEN];
            room      = (uint16_t)(buf.capacity - (uint16_t)ETH_HDR_LEN);
            ipHdr     = Eth_Ipv4_BuildHeader(ipPayload, room, srcIp, dstIp,
                                             (uint8_t)ETH_TCP_PROTOCOL, tcpLen);

            if ((ipHdr == 0U) || (((uint32_t)ipHdr + (uint32_t)tcpLen) > (uint32_t)room))
            {
                (void)Eth_Net_SendFrame(&buf, 0U);
                ret = ETH_E_TOO_LONG;
            }
            else
            {
                tcp = &ipPayload[ipHdr];
                for (i = 0UL; i < (uint32_t)tcpLen; i++)
                {
                    tcp[i] = local[i];
                }
                ret = Eth_Net_SendFrame(&buf, (uint16_t)(ipHdr + tcpLen));
            }
        }

        if (ret == ETH_OK)
        {
            Eth_TcpStats.txSegments++;
        }
        else
        {
            Eth_TcpStats.txFailed++;
        }
    }

    return ret;
}

/** \brief <SEQ=SND.NXT><ACK=RCV.NXT><CTL=ACK>, with the live window. */
static Eth_ReturnType Eth_Tcp_EmitAck(Eth_Tcp_TcbType *t)
{
    uint32_t       wnd = Eth_Tcp_RcvWindow(t);
    Eth_ReturnType ret;

    ret = Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                       t->sndNxt, t->rcvNxt, (uint8_t)ETH_TCP_FLAG_ACK, wnd,
                       false, NULL, 0U);
    if (ret == ETH_OK)
    {
        t->rcvWndAdv = wnd;
    }

    return ret;
}

/**
 * \brief Reset a station that has no connection here, RFC 9293 3.10.7.1.
 *
 * \details
 * Two forms, chosen by the offending segment's ACK bit, each shaped to be
 * acceptable to the station that sent it. ACK off:
 * <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>, where SEG.LEN counts a SYN.
 * ACK on: <SEQ=SEG.ACK><CTL=RST>. Never called for a segment carrying RST.
 */
static void Eth_Tcp_EmitRstFor(const Eth_Tcp_SegType *seg)
{
    if ((seg->flags & (uint8_t)ETH_TCP_FLAG_ACK) != 0U)
    {
        (void)Eth_Tcp_Emit(&seg->srcMac, seg->srcIp, seg->dstPort, seg->srcPort,
                           seg->ack, 0UL, (uint8_t)ETH_TCP_FLAG_RST, 0UL,
                           false, NULL, 0U);
    }
    else
    {
        (void)Eth_Tcp_Emit(&seg->srcMac, seg->srcIp, seg->dstPort, seg->srcPort,
                           0UL, seg->seq + seg->segLen,
                           (uint8_t)(ETH_TCP_FLAG_RST | ETH_TCP_FLAG_ACK), 0UL,
                           false, NULL, 0U);
    }
    Eth_TcpStats.rstSent++;
}

/** \brief <SEQ=SND.NXT><CTL=RST> to the connected peer, RFC 9293 3.10.5. */
static void Eth_Tcp_EmitRst(Eth_Tcp_TcbType *t)
{
    (void)Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                       t->sndNxt, 0UL, (uint8_t)ETH_TCP_FLAG_RST, 0UL,
                       false, NULL, 0U);
    Eth_TcpStats.rstSent++;
}

/** \brief SYN or SYN-ACK, with our MSS. */
static Eth_ReturnType Eth_Tcp_EmitSyn(Eth_Tcp_TcbType *t, bool withAck)
{
    uint8_t        flags = (uint8_t)ETH_TCP_FLAG_SYN;
    uint32_t       wnd   = Eth_Tcp_RcvWindow(t);
    Eth_ReturnType ret;

    if (withAck)
    {
        flags |= (uint8_t)ETH_TCP_FLAG_ACK;
    }

    ret = Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                       t->iss, t->rcvNxt, flags, wnd, true, NULL, 0U);
    if (ret == ETH_OK)
    {
        t->rcvWndAdv = wnd;
    }

    return ret;
}

/* ====================================================================== */
/* Output - the sender                                                     */
/* ====================================================================== */

/** \brief Octets queued in the ring but not yet sent. */
static uint32_t Eth_Tcp_Unsent(const Eth_Tcp_TcbType *t)
{
    uint32_t inflight = Eth_Tcp_FlightSize(t);
    uint32_t dataInFlight;

    /* A sent FIN is in flight but not in the ring. */
    if (t->finSent && (inflight > 0UL))
    {
        dataInFlight = inflight - 1UL;
    }
    else
    {
        dataInFlight = inflight;
    }

    return ((uint32_t)t->sndRing.count > dataInFlight) ? ((uint32_t)t->sndRing.count - dataInFlight) : 0UL;
}

/**
 * \brief Send everything the windows allow, then the FIN if one is due.
 *
 * \details
 * Called after anything that could have made sending possible: new data
 * queued, an ACK that freed window, a window update, a probe answered.
 * Segments are cut from the send ring at the offset SND.NXT − SND.UNA, up
 * to the smaller of the congestion window and the peer's window, and up to
 * the peer's MSS each. The RTO timer starts with the first segment in
 * flight, and one segment per window is timed for the RTT estimate.
 *
 * Nagle (RFC 9293 3.7.4): with data already unacknowledged, a partial
 * segment is held back until it fills or the outstanding data is
 * acknowledged. A FIN riding the last segment is not held.
 */
static void Eth_Tcp_Output(Eth_Tcp_TcbType *t)
{
    uint32_t       inflight;
    uint32_t       unsent;
    uint32_t       window;
    uint32_t       avail;
    uint8_t        flags;
    uint8_t        seg[ETH_CFG_TCP_MSS];
    uint32_t       wnd;
    bool           canSend;
    bool           sendFin;
    bool           hold;
    Eth_ReturnType ret;

    canSend = (t->state == ETH_TCP_ESTABLISHED) || (t->state == ETH_TCP_CLOSE_WAIT) ||
              (t->state == ETH_TCP_FIN_WAIT_1)  || (t->state == ETH_TCP_CLOSING) ||
              (t->state == ETH_TCP_LAST_ACK);

    while (canSend)
    {
        inflight = Eth_Tcp_FlightSize(t);
        unsent   = Eth_Tcp_Unsent(t);
        window   = (t->cwnd < t->sndWnd) ? t->cwnd : t->sndWnd;
        avail    = 0UL;

        if (window > inflight)
        {
            avail = window - inflight;
            if (avail > unsent)
            {
                avail = unsent;
            }
            if (avail > t->sndMss)
            {
                avail = t->sndMss;
            }
        }

        /* The FIN rides the last of the data, or goes alone once the data
         * has gone - alone even into a zero window, as BSD does, because a
         * bare FIN is how the peer learns that nothing more is coming. */
        sendFin = t->finQueued && !t->finSent && (avail == unsent);

        /* Nagle: a partial segment while data is outstanding waits, unless
         * it is the last of the queue and carries the FIN. */
        hold = (avail > 0UL) && (avail < t->sndMss) && (inflight > 0UL) &&
               !t->noDelay && !sendFin;

        if (t->finSent)
        {
            canSend = false;    /* Nothing may follow a FIN. */
        }
        else if ((avail == 0UL) && !sendFin)
        {
            /* Window full. If it is the peer's window that is zero and we
             * have something to say, the persist timer takes over. */
            if ((t->sndWnd == 0UL) && (unsent > 0UL) && !t->persistRunning)
            {
                t->persistRunning  = true;
                t->persistInterval = t->rto;
                t->persistDeadline = Eth_Tcp_Now() + t->persistInterval;
            }
            canSend = false;
        }
        else if (hold)
        {
            canSend = false;
        }
        else
        {
            flags = (uint8_t)ETH_TCP_FLAG_ACK;
            if ((avail > 0UL) && (avail == unsent))
            {
                flags |= (uint8_t)ETH_TCP_FLAG_PSH;
            }
            if (sendFin)
            {
                flags |= (uint8_t)ETH_TCP_FLAG_FIN;
            }

            Eth_Tcp_RingPeek(&t->sndRing, (uint16_t)(inflight & 0xFFFFUL), seg, (uint16_t)avail);
            wnd = Eth_Tcp_RcvWindow(t);
            ret = Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                               t->sndNxt, t->rcvNxt, flags, wnd, false, seg, (uint16_t)avail);

            if (ret != ETH_OK)
            {
                canSend = false;    /* Transmit ring full; next event. */
            }
            else
            {
                t->rcvWndAdv = wnd;
                Eth_TcpStats.txDataOctets += avail;

                if (!t->rttSampling && (avail > 0UL))
                {
                    t->rttSampling = true;
                    t->rttSeq      = t->sndNxt + avail;
                    t->rttStartMs  = Eth_Tcp_Now();
                }

                t->sndNxt += avail;

                if (sendFin)
                {
                    t->sndNxt += 1UL;
                    t->finSent = true;
                    if (t->state == ETH_TCP_ESTABLISHED)
                    {
                        t->state = ETH_TCP_FIN_WAIT_1;
                    }
                    else if (t->state == ETH_TCP_CLOSE_WAIT)
                    {
                        t->state = ETH_TCP_LAST_ACK;
                    }
                    else
                    {
                        /* Already a closing state. */
                    }
                }

                if (Eth_Tcp_SeqGt(t->sndNxt, t->sndMax))
                {
                    t->sndMax = t->sndNxt;
                }

                if (!t->rtoRunning)
                {
                    Eth_Tcp_StartRto(t);
                }
            }
        }
    }
}

/* ====================================================================== */
/* Retransmission - RTO expiry                                             */
/* ====================================================================== */

/**
 * \brief Re-send the oldest unacknowledged segment.
 *
 * \details
 * RFC 6298 section 5: retransmit, double the RTO, restart the timer. Karn's
 * rule: an RTT sample in progress is abandoned, because an ACK arriving now
 * cannot be attributed to the first or second copy. RFC 5681 3.1: the
 * congestion window collapses to one segment and ssthresh is set from the
 * flight size.
 */
static void Eth_Tcp_Retransmit(Eth_Tcp_TcbType *t)
{
    uint32_t len;
    uint8_t  flags;
    uint8_t  seg[ETH_CFG_TCP_MSS];
    uint32_t wnd;

    Eth_TcpStats.retransmits++;
    Eth_TcpStats.rtoBackoffs++;
    t->retries++;
    t->rttSampling = false;

    Eth_Tcp_OnLoss(t);
    t->cwnd       = t->sndMss;
    t->inRecovery = false;
    t->dupAcks    = 0U;
    t->rto        = Eth_Tcp_ClampRto(t->rto * 2UL);

    if (t->state == ETH_TCP_SYN_SENT)
    {
        (void)Eth_Tcp_EmitSyn(t, false);
    }
    else if (t->state == ETH_TCP_SYN_RECEIVED)
    {
        (void)Eth_Tcp_EmitSyn(t, true);
    }
    else
    {
        len = (uint32_t)t->sndRing.count;
        if (len > t->sndMss)
        {
            len = t->sndMss;
        }
        flags = (uint8_t)ETH_TCP_FLAG_ACK;
        if ((len > 0UL) && (len == (uint32_t)t->sndRing.count))
        {
            flags |= (uint8_t)ETH_TCP_FLAG_PSH;
        }
        if (t->finSent && (len == (uint32_t)t->sndRing.count))
        {
            /* The FIN sits right after the last data octet, so the segment
             * carrying the tail of the ring carries it again. */
            flags |= (uint8_t)ETH_TCP_FLAG_FIN;
        }

        Eth_Tcp_RingPeek(&t->sndRing, 0U, seg, (uint16_t)len);
        wnd = Eth_Tcp_RcvWindow(t);
        if (Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                         t->sndUna, t->rcvNxt, flags, wnd, false, seg, (uint16_t)len) == ETH_OK)
        {
            t->rcvWndAdv = wnd;
        }
    }

    Eth_Tcp_StartRto(t);
}

/* ====================================================================== */
/* Segment processing                                                      */
/* ====================================================================== */

/** \brief Read the MSS option from a SYN, if present and well formed. */
static uint32_t Eth_Tcp_ParseMss(const uint8_t *tcp, uint32_t hdrLen)
{
    uint32_t i    = (uint32_t)ETH_TCP_OFF_OPTIONS;
    uint32_t mss  = 0UL;
    uint8_t  kind;
    uint8_t  olen;
    bool     done = false;

    while (!done && (i < hdrLen))
    {
        kind = tcp[i];
        if (kind == (uint8_t)ETH_TCP_OPT_EOL)
        {
            done = true;
        }
        else if (kind == (uint8_t)ETH_TCP_OPT_NOP)
        {
            i++;
        }
        else if ((i + 1UL) >= hdrLen)
        {
            done = true;    /* A kind with no room for its length. */
        }
        else
        {
            olen = tcp[i + 1UL];
            if ((olen < 2U) || ((i + (uint32_t)olen) > hdrLen))
            {
                done = true;    /* Malformed; stop reading options. */
            }
            else
            {
                if ((kind == (uint8_t)ETH_TCP_OPT_MSS) && (olen == (uint8_t)ETH_TCP_OPT_MSS_LEN))
                {
                    mss = (uint32_t)Eth_Net_ReadBe16(&tcp[i + 2UL]);
                }
                i += (uint32_t)olen;
            }
        }
    }

    return mss;
}

/** \brief Apply the peer's MSS from its SYN: theirs, ours, or the default. */
static void Eth_Tcp_ApplyPeerMss(Eth_Tcp_TcbType *t, uint32_t peerMss)
{
    uint32_t m = (peerMss != 0UL) ? peerMss : (uint32_t)ETH_TCP_DEFAULT_MSS;

    if (m > (uint32_t)ETH_CFG_TCP_MSS)
    {
        m = (uint32_t)ETH_CFG_TCP_MSS;
    }
    if (m < 64UL)
    {
        m = 64UL;   /* A pathological option; refuse to send single octets. */
    }
    t->sndMss   = m;
    t->cwnd     = Eth_Tcp_InitialCwnd(m);
    t->ssthresh = ETH_TCP_WINDOW_MAX;
}

/** \brief Fresh ISN from the clock and the stride. */
static uint32_t Eth_Tcp_NewIsn(void)
{
    uint32_t isn = (Eth_Tcp_Now() * ETH_TCP_ISN_PER_MS) + Eth_Tcp_IsnSalt;

    Eth_Tcp_IsnSalt += ETH_TCP_ISN_STRIDE;

    return isn;
}

/** \brief RFC 9293 3.10.7.2: a segment arrives for a listening port. */
static void Eth_Tcp_InListen(const Eth_Tcp_SegType *seg, const Eth_Tcp_ListenerType *l)
{
    Eth_Tcp_TcbType *t;

    if ((seg->flags & (uint8_t)ETH_TCP_FLAG_RST) != 0U)
    {
        /* Ignored. */
    }
    else if ((seg->flags & (uint8_t)ETH_TCP_FLAG_ACK) != 0U)
    {
        Eth_Tcp_EmitRstFor(seg);
    }
    else if ((seg->flags & (uint8_t)ETH_TCP_FLAG_SYN) != 0U)
    {
        t = Eth_Tcp_AllocTcb();
        if (t == NULL)
        {
            Eth_TcpStats.refusedBusy++;
            Eth_Tcp_EmitRstFor(seg);
        }
        else
        {
            t->localPort  = seg->dstPort;
            t->remotePort = seg->srcPort;
            t->remoteIp   = seg->srcIp;
            t->remoteMac  = seg->srcMac;
            t->callback   = l->callback;
            t->irs        = seg->seq;
            t->rcvNxt     = seg->seq + 1UL;
            t->sndWnd     = seg->wnd;
            t->sndWl1     = seg->seq;
            t->sndWl2     = 0UL;
            Eth_Tcp_ApplyPeerMss(t, seg->mss);
            t->iss        = Eth_Tcp_NewIsn();
            t->sndUna     = t->iss;
            t->sndNxt     = t->iss + 1UL;
            t->sndMax     = t->iss + 1UL;
            t->lastRxMs   = Eth_Tcp_Now();

            if (Eth_Tcp_EmitSyn(t, true) == ETH_OK)
            {
                t->state = ETH_TCP_SYN_RECEIVED;
                Eth_Tcp_StartRto(t);
            }
            else
            {
                Eth_Tcp_ResetTcb(Eth_Tcp_Handle(t));
            }
        }
    }
    else
    {
        /* Dropped. */
    }
}

/** \brief RFC 9293 3.10.7.3: a segment arrives in SYN-SENT. */
static void Eth_Tcp_InSynSent(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    bool hasAck = ((seg->flags & (uint8_t)ETH_TCP_FLAG_ACK) != 0U);
    bool ackOk  = false;

    if (hasAck)
    {
        /* Acknowledges our SYN: SND.UNA < SEG.ACK <= SND.NXT. */
        ackOk = Eth_Tcp_SeqInRange(seg->ack, t->sndUna + 1UL, t->sndMax - t->sndUna);
        if (!ackOk && ((seg->flags & (uint8_t)ETH_TCP_FLAG_RST) == 0U))
        {
            Eth_Tcp_EmitRstFor(seg);
        }
    }

    if (hasAck && !ackOk)
    {
        /* Dropped; the reset for it went above. */
    }
    else if ((seg->flags & (uint8_t)ETH_TCP_FLAG_RST) != 0U)
    {
        if (ackOk)
        {
            Eth_TcpStats.rstRx++;
            Eth_TcpStats.connectFailed++;
            Eth_Tcp_Release(t, ETH_TCP_EVENT_CONNECT_FAILED);
        }
    }
    else if ((seg->flags & (uint8_t)ETH_TCP_FLAG_SYN) != 0U)
    {
        t->irs    = seg->seq;
        t->rcvNxt = seg->seq + 1UL;
        Eth_Tcp_ApplyPeerMss(t, seg->mss);

        if (ackOk)
        {
            t->sndUna  = seg->ack;
            t->sndWnd  = seg->wnd;
            t->sndWl1  = seg->seq;
            t->sndWl2  = seg->ack;
            t->state   = ETH_TCP_ESTABLISHED;
            t->retries = 0U;
            Eth_Tcp_StopRto(t);
            Eth_TcpStats.connected++;
            (void)Eth_Tcp_EmitAck(t);
            Eth_Tcp_Notify(t, ETH_TCP_EVENT_CONNECTED);
            if (t->state == ETH_TCP_ESTABLISHED)
            {
                Eth_Tcp_Output(t);
            }
        }
        else
        {
            /* Simultaneous open: both sent SYN. Answer with SYN-ACK. */
            t->state = ETH_TCP_SYN_RECEIVED;
            (void)Eth_Tcp_EmitSyn(t, true);
            Eth_Tcp_StartRto(t);
        }
    }
    else
    {
        /* Neither SYN nor RST: dropped. */
    }
}

/** \brief Step 1: sequence acceptability, RFC 9293 Table 6. */
static Eth_Tcp_StepType Eth_Tcp_Step1Sequence(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    Eth_Tcp_StepType verdict;
    uint32_t         rcvWnd = (uint32_t)Eth_Tcp_RingFree(&t->rcvRing);
    uint32_t         last;
    bool             ok;

    if (seg->segLen == 0UL)
    {
        ok = (rcvWnd == 0UL) ? (seg->seq == t->rcvNxt)
                             : Eth_Tcp_SeqInRange(seg->seq, t->rcvNxt, rcvWnd);
    }
    else if (rcvWnd == 0UL)
    {
        /* A zero window admits no data - but an ACK that opens OUR sending
         * is still worth seeing. A segment starting exactly at RCV.NXT is
         * accepted for its ACK; step 7 will find no room and take nothing. */
        ok = (seg->seq == t->rcvNxt);
    }
    else
    {
        last = seg->seq + seg->segLen - 1UL;
        ok = Eth_Tcp_SeqInRange(seg->seq, t->rcvNxt, rcvWnd) ||
             Eth_Tcp_SeqInRange(last, t->rcvNxt, rcvWnd) ||
             (Eth_Tcp_SeqLt(seg->seq, t->rcvNxt) && Eth_Tcp_SeqGeq(last, t->rcvNxt));
    }

    if (ok)
    {
        verdict = ETH_TCP_STEP_CONTINUE;
    }
    else
    {
        Eth_TcpStats.rxOutOfWindow++;
        if ((seg->flags & (uint8_t)ETH_TCP_FLAG_RST) == 0U)
        {
            (void)Eth_Tcp_EmitAck(t);
        }
        verdict = ETH_TCP_STEP_DONE;
    }

    return verdict;
}

/**
 * \brief Step 2: the RST bit.
 *
 * \details
 * RFC 5961 section 3.2 tightens RFC 9293 here: a RST aborts only if its
 * sequence number is exactly RCV.NXT. One that is merely inside the window
 * gets a challenge ACK, so that a blind attacker guessing a sequence
 * number within the window cannot kill the connection - and so that a
 * peer whose RST is a number ahead of its own FIN, which Windows does when
 * an application closes a socket in CLOSE-WAIT, is answered rather than
 * obeyed. In TIME-WAIT a RST is ignored outright (RFC 1337: the TIME-WAIT
 * assassination hazard). Step 1 has already checked the window.
 */
static Eth_Tcp_StepType Eth_Tcp_Step2Rst(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    Eth_Tcp_StepType verdict = ETH_TCP_STEP_CONTINUE;

    if ((seg->flags & (uint8_t)ETH_TCP_FLAG_RST) != 0U)
    {
        Eth_TcpStats.rstRx++;
        if (t->state == ETH_TCP_TIME_WAIT)
        {
            /* Ignored. The block frees itself at 2 MSL. */
        }
        else if (seg->seq != t->rcvNxt)
        {
            Eth_TcpStats.challengeAcks++;
            (void)Eth_Tcp_EmitAck(t);
        }
        else if (t->state == ETH_TCP_SYN_RECEIVED)
        {
            /* The application was never told; quietly back to nothing. */
            Eth_Tcp_ResetTcb(Eth_Tcp_Handle(t));
        }
        else
        {
            Eth_TcpStats.aborted++;
            Eth_Tcp_Release(t, ETH_TCP_EVENT_ABORTED);
        }
        verdict = ETH_TCP_STEP_DONE;
    }

    return verdict;
}

/* Step 3: security and precedence - not implemented; slot kept. */

/** \brief Step 4: a SYN inside a connection gets a challenge ACK, RFC 5961. */
static Eth_Tcp_StepType Eth_Tcp_Step4Syn(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    Eth_Tcp_StepType verdict = ETH_TCP_STEP_CONTINUE;

    if ((seg->flags & (uint8_t)ETH_TCP_FLAG_SYN) != 0U)
    {
        Eth_TcpStats.challengeAcks++;
        (void)Eth_Tcp_EmitAck(t);
        verdict = ETH_TCP_STEP_DONE;
    }

    return verdict;
}

/**
 * \brief Apply a window update if the segment is newer than the last that
 *        gave us one. RFC 9293 3.10.7.4 step 5, ESTABLISHED.
 */
static void Eth_Tcp_UpdateWindow(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    bool newer = Eth_Tcp_SeqLt(t->sndWl1, seg->seq) ||
                 ((t->sndWl1 == seg->seq) && !Eth_Tcp_SeqGt(t->sndWl2, seg->ack));

    if (newer)
    {
        t->sndWnd = seg->wnd;
        t->sndWl1 = seg->seq;
        t->sndWl2 = seg->ack;

        if ((t->sndWnd > 0UL) && t->persistRunning)
        {
            t->persistRunning = false;
        }
    }
}

/** \brief Fast retransmit the segment at SND.UNA, RFC 5681 3.2 step 2. */
static void Eth_Tcp_FastRetransmit(Eth_Tcp_TcbType *t)
{
    uint8_t  seg[ETH_CFG_TCP_MSS];
    uint32_t len = (uint32_t)t->sndRing.count;
    uint32_t wnd;
    uint8_t  flags = (uint8_t)ETH_TCP_FLAG_ACK;

    if (len > t->sndMss)
    {
        len = t->sndMss;
    }
    if (t->finSent && (len == (uint32_t)t->sndRing.count))
    {
        flags |= (uint8_t)ETH_TCP_FLAG_FIN;
    }
    Eth_Tcp_RingPeek(&t->sndRing, 0U, seg, (uint16_t)len);
    wnd = Eth_Tcp_RcvWindow(t);
    if (Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                     t->sndUna, t->rcvNxt, flags, wnd, false, seg, (uint16_t)len) == ETH_OK)
    {
        t->rcvWndAdv = wnd;
    }
    Eth_TcpStats.fastRetransmits++;
}

/**
 * \brief Step 5: the ACK field.
 *
 * \details
 * Where retransmission is settled and congestion control runs. A new ACK
 * frees send-ring space, restarts the timer for what remains, and grows the
 * congestion window; a duplicate ACK counts toward fast retransmit; an ACK
 * of our FIN moves the closing states along. In SYN-RECEIVED an acceptable
 * ACK completes the handshake and processing CONTINUES - the same segment
 * may carry data and a FIN.
 */
static Eth_Tcp_StepType Eth_Tcp_Step5Ack(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    Eth_Tcp_StepType verdict = ETH_TCP_STEP_CONTINUE;
    uint32_t         acked;
    uint32_t         dataAcked;
    uint32_t         ringData;
    uint32_t         now;
    bool             finAcked;
    bool             acceptable;
    bool             isDup;
    uint16_t         countBefore;

    if ((seg->flags & (uint8_t)ETH_TCP_FLAG_ACK) == 0U)
    {
        verdict = ETH_TCP_STEP_DONE;
    }
    else
    {
        /* SND.UNA < SEG.ACK <= SND.MAX. SND.MAX rather than SND.NXT because
         * a zero-window probe is sent beyond SND.NXT without advancing it,
         * and the peer may accept the probe octet (RFC 9293 3.8.6.1). */
        acceptable = Eth_Tcp_SeqInRange(seg->ack, t->sndUna + 1UL, t->sndMax - t->sndUna);

        if (t->state == ETH_TCP_SYN_RECEIVED)
        {
            if (acceptable)
            {
                t->state   = ETH_TCP_ESTABLISHED;
                t->sndUna  = seg->ack;
                t->sndWnd  = seg->wnd;
                t->sndWl1  = seg->seq;
                t->sndWl2  = seg->ack;
                t->retries = 0U;
                Eth_Tcp_StopRto(t);
                Eth_TcpStats.accepted++;
                Eth_Tcp_Notify(t, ETH_TCP_EVENT_ACCEPTED);
                if (t->state != ETH_TCP_ESTABLISHED)
                {
                    verdict = ETH_TCP_STEP_DONE;    /* Callback closed it. */
                }
                else
                {
                    Eth_Tcp_Output(t);              /* Data queued early. */
                }
            }
            else
            {
                Eth_Tcp_EmitRstFor(seg);
                verdict = ETH_TCP_STEP_DONE;
            }
        }
        else if (acceptable)
        {
            now         = Eth_Tcp_Now();
            acked       = seg->ack - t->sndUna;
            countBefore = t->sndRing.count;
            ringData    = (uint32_t)t->sndRing.count;

            /* RTT: only if the timed segment is covered and was never
             * retransmitted - Karn; retransmission clears rttSampling. */
            if (t->rttSampling && Eth_Tcp_SeqGeq(seg->ack, t->rttSeq))
            {
                Eth_Tcp_RttSample(t, now - t->rttStartMs);
                t->rttSampling = false;
            }

            /* The ring holds data only; a FIN in flight is one sequence
             * number that is not in it. */
            finAcked  = t->finSent && (seg->ack == t->sndMax);
            dataAcked = (acked > ringData) ? ringData : acked;
            (void)Eth_Tcp_RingDrop(&t->sndRing, (uint16_t)dataAcked);
            t->sndUna  = seg->ack;
            t->retries = 0U;
            if (Eth_Tcp_SeqLt(t->sndNxt, t->sndUna))
            {
                t->sndNxt = t->sndUna;      /* The probe octet was taken. */
            }

            if (t->inRecovery)
            {
                if (Eth_Tcp_SeqGeq(seg->ack, t->recover))
                {
                    t->cwnd       = t->ssthresh;    /* Deflate, RFC 5681 3.2 (6). */
                    t->inRecovery = false;
                }
                /* A partial ACK inside recovery: NewReno (RFC 6582) would
                 * retransmit the next hole here. This implementation lets
                 * the RTO handle it - one RTO per extra loss in a window. */
            }
            else if (t->cwnd < t->ssthresh)
            {
                t->cwnd += (acked < t->sndMss) ? acked : t->sndMss;     /* Slow start. */
            }
            else
            {
                t->cwnd += (t->sndMss * t->sndMss) / ((t->cwnd > 0UL) ? t->cwnd : 1UL);
            }
            t->dupAcks = 0U;

            Eth_Tcp_UpdateWindow(t, seg);

            if (t->sndUna == t->sndNxt)
            {
                Eth_Tcp_StopRto(t);
            }
            else
            {
                Eth_Tcp_StartRto(t);
            }

            if (finAcked)
            {
                if (t->state == ETH_TCP_FIN_WAIT_1)
                {
                    t->state = ETH_TCP_FIN_WAIT_2;
                }
                else if (t->state == ETH_TCP_CLOSING)
                {
                    t->state      = ETH_TCP_TIME_WAIT;
                    t->twDeadline = now + (2UL * (uint32_t)ETH_CFG_TCP_MSL_MS);
                }
                else if (t->state == ETH_TCP_LAST_ACK)
                {
                    Eth_TcpStats.closedClean++;
                    Eth_Tcp_Release(t, ETH_TCP_EVENT_CLOSED);
                    verdict = ETH_TCP_STEP_DONE;
                }
                else
                {
                    /* Unreachable by construction of finSent. */
                }
            }

            if ((verdict == ETH_TCP_STEP_CONTINUE) && (t->sndRing.count < countBefore))
            {
                Eth_Tcp_Notify(t, ETH_TCP_EVENT_SENT);
            }
            if ((verdict == ETH_TCP_STEP_CONTINUE) && (t->state != ETH_TCP_CLOSED))
            {
                Eth_Tcp_Output(t);
            }
        }
        else if (seg->ack == t->sndUna)
        {
            /* RFC 5681 2's duplicate: no data, something outstanding, no
             * SYN or FIN, and the window unchanged. */
            isDup = (seg->dataLen == 0UL) && (Eth_Tcp_FlightSize(t) > 0UL) &&
                    ((seg->flags & (uint8_t)(ETH_TCP_FLAG_SYN | ETH_TCP_FLAG_FIN)) == 0U) &&
                    (seg->wnd == t->sndWnd);

            if (isDup)
            {
                Eth_TcpStats.dupAcksRx++;
                t->dupAcks++;

                if (t->dupAcks == (uint8_t)ETH_TCP_DUP_ACK_THRESHOLD)
                {
                    /* The segment at SND.UNA is presumed lost: resend it
                     * now, halve, and inflate by the three segments known
                     * to have left the network (RFC 5681 3.2 steps 2-3). */
                    Eth_Tcp_OnLoss(t);
                    t->recover     = t->sndNxt;
                    t->inRecovery  = true;
                    t->rttSampling = false;
                    Eth_Tcp_FastRetransmit(t);
                    t->cwnd = t->ssthresh + (3UL * t->sndMss);
                }
                else if ((t->dupAcks > (uint8_t)ETH_TCP_DUP_ACK_THRESHOLD) && t->inRecovery)
                {
                    t->cwnd += t->sndMss;       /* Step 4: one more left. */
                    Eth_Tcp_Output(t);
                }
                else
                {
                    /* Counted, nothing else. */
                }
            }
            else
            {
                Eth_Tcp_UpdateWindow(t, seg);
                if (t->sndWnd > 0UL)
                {
                    Eth_Tcp_Output(t);
                }
            }
        }
        else if (Eth_Tcp_SeqGt(seg->ack, t->sndMax))
        {
            (void)Eth_Tcp_EmitAck(t);   /* Acknowledges the unsent. */
            verdict = ETH_TCP_STEP_DONE;
        }
        else
        {
            /* Older than SND.UNA: ignored. */
        }
    }

    return verdict;
}

/* Step 6: URG - not implemented; slot kept before the text on purpose. */

/**
 * \brief Step 7: segment text.
 *
 * \details
 * In-order data goes into the receive ring - as much as fits - and RCV.NXT
 * advances over exactly what was taken, so the acknowledgement never
 * promises more than the ring holds. Data overlapping the left of RCV.NXT
 * is trimmed. Data beyond RCV.NXT is held in the single out-of-order slot
 * if it is empty, and a duplicate ACK goes out at once so the peer learns
 * where the hole is. When in-order data closes the gap, the held segment is
 * appended in the same step and both are acknowledged together.
 */
static Eth_Tcp_StepType Eth_Tcp_Step7Text(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg, bool *ackOwed)
{
    const uint8_t   *data = seg->data;
    uint32_t         len  = seg->dataLen;
    uint32_t         seq  = seg->seq;
    uint32_t         skip;
    uint16_t         put;
    uint16_t         put2;
    uint16_t         k;
    Eth_Tcp_ConnType h    = Eth_Tcp_Handle(t);
    bool             gotData = false;
    bool             accepts = (t->state == ETH_TCP_ESTABLISHED) ||
                               (t->state == ETH_TCP_FIN_WAIT_1) ||
                               (t->state == ETH_TCP_FIN_WAIT_2);

    if ((len > 0UL) && accepts)
    {
        if (Eth_Tcp_SeqLt(seq, t->rcvNxt))
        {
            skip = t->rcvNxt - seq;
            if (skip >= len)
            {
                Eth_TcpStats.rxTrimmed += len;
                len = 0UL;
            }
            else
            {
                Eth_TcpStats.rxTrimmed += skip;
                data = &data[skip];
                len -= skip;
                seq  = t->rcvNxt;
            }
        }

        if (len == 0UL)
        {
            *ackOwed = true;
        }
        else if (seq == t->rcvNxt)
        {
            put = Eth_Tcp_RingPut(&t->rcvRing, data, (uint16_t)((len > 65535UL) ? 65535UL : len));
            Eth_TcpStats.rxDataOctets += put;
            Eth_TcpStats.rxRingFull   += (len - put);
            t->rcvNxt += put;
            gotData = (put > 0U);

            if (t->oooValid && (t->oooSeq == t->rcvNxt))
            {
                /* The held segment joins on. */
                put2 = Eth_Tcp_RingPut(&t->rcvRing, Eth_Tcp_OooPool[h], t->oooLen);
                Eth_TcpStats.rxDataOctets += put2;
                t->rcvNxt += put2;
                if (put2 == t->oooLen)
                {
                    t->oooValid = false;
                    Eth_TcpStats.rxOooMerged++;
                }
                else
                {
                    /* Ring filled part way: keep the remainder, re-based. */
                    for (k = 0U; k < (uint16_t)(t->oooLen - put2); k++)
                    {
                        Eth_Tcp_OooPool[h][k] = Eth_Tcp_OooPool[h][(uint16_t)(k + put2)];
                    }
                    t->oooLen = (uint16_t)(t->oooLen - put2);
                    t->oooSeq = t->rcvNxt;
                }
            }
            else if (t->oooValid && Eth_Tcp_SeqLt(t->oooSeq, t->rcvNxt))
            {
                t->oooValid = false;    /* Overtaken by an in-order resend. */
            }
            else
            {
                /* A gap still ahead of it, or nothing held. */
            }

            *ackOwed = true;
        }
        else
        {
            /* A gap before it. Hold if the slot is free and it is inside
             * what the ring could take; then a duplicate ACK, at once, so
             * the sender's fast retransmit can count it. */
            if (!t->oooValid && (len <= (uint32_t)ETH_CFG_TCP_MSS) &&
                Eth_Tcp_SeqInRange(seq, t->rcvNxt, (uint32_t)Eth_Tcp_RingFree(&t->rcvRing)))
            {
                for (k = 0U; k < (uint16_t)len; k++)
                {
                    Eth_Tcp_OooPool[h][k] = data[k];
                }
                t->oooSeq   = seq;
                t->oooLen   = (uint16_t)len;
                t->oooValid = true;
                Eth_TcpStats.rxOooHeld++;
            }
            else
            {
                Eth_TcpStats.rxOooDropped++;
            }
            Eth_TcpStats.dupAcksTx++;
            (void)Eth_Tcp_EmitAck(t);
        }

        if (gotData)
        {
            Eth_Tcp_Notify(t, ETH_TCP_EVENT_DATA);
        }
    }
    else if (len > 0UL)
    {
        *ackOwed = true;    /* Data after the peer's FIN: re-acknowledge. */
    }
    else
    {
        /* No text. */
    }

    return (Eth_Tcp_Conns[h].state == ETH_TCP_CLOSED) ? ETH_TCP_STEP_DONE : ETH_TCP_STEP_CONTINUE;
}

/** \brief Step 8: the FIN bit - after the text, never before. */
static Eth_Tcp_StepType Eth_Tcp_Step8Fin(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg, bool *ackOwed)
{
    uint32_t finSeq;
    uint32_t now;

    if ((seg->flags & (uint8_t)ETH_TCP_FLAG_FIN) != 0U)
    {
        finSeq = seg->seq + seg->dataLen;

        if (t->rcvNxt == finSeq)
        {
            t->rcvNxt = finSeq + 1UL;
            *ackOwed  = true;
            now       = Eth_Tcp_Now();

            switch (t->state)
            {
                case ETH_TCP_SYN_RECEIVED:
                case ETH_TCP_ESTABLISHED:
                    t->state = ETH_TCP_CLOSE_WAIT;
                    Eth_Tcp_Notify(t, ETH_TCP_EVENT_PEER_CLOSED);
                    break;

                case ETH_TCP_FIN_WAIT_1:
                    t->state = ETH_TCP_CLOSING;     /* Both closing at once. */
                    Eth_Tcp_Notify(t, ETH_TCP_EVENT_PEER_CLOSED);
                    break;

                case ETH_TCP_FIN_WAIT_2:
                    t->state      = ETH_TCP_TIME_WAIT;
                    t->twDeadline = now + (2UL * (uint32_t)ETH_CFG_TCP_MSL_MS);
                    Eth_Tcp_StopRto(t);
                    Eth_Tcp_Notify(t, ETH_TCP_EVENT_PEER_CLOSED);
                    break;

                case ETH_TCP_TIME_WAIT:
                    t->twDeadline = now + (2UL * (uint32_t)ETH_CFG_TCP_MSL_MS);
                    break;

                case ETH_TCP_CLOSE_WAIT:
                case ETH_TCP_CLOSING:
                case ETH_TCP_LAST_ACK:
                default:
                    /* A retransmitted FIN: re-acknowledged, no transition. */
                    break;
            }
        }
        else
        {
            *ackOwed = true;
        }
    }

    return ETH_TCP_STEP_DONE;
}

/** \brief Steps 1-8 for a synchronised connection, flat, in order. */
static void Eth_Tcp_InConnection(Eth_Tcp_TcbType *t, const Eth_Tcp_SegType *seg)
{
    Eth_Tcp_StepType v;
    bool             ackOwed      = false;
    uint32_t         sndNxtBefore = t->sndNxt;
    Eth_Tcp_ConnType h            = Eth_Tcp_Handle(t);

    t->lastRxMs = Eth_Tcp_Now();

    v = Eth_Tcp_Step1Sequence(t, seg);
    if (v == ETH_TCP_STEP_CONTINUE)
    {
        v = Eth_Tcp_Step2Rst(t, seg);
    }
    /* Step 3: security - no-op. */
    if ((v == ETH_TCP_STEP_CONTINUE) && (Eth_Tcp_Conns[h].state != ETH_TCP_CLOSED))
    {
        v = Eth_Tcp_Step4Syn(t, seg);
    }
    if ((v == ETH_TCP_STEP_CONTINUE) && (Eth_Tcp_Conns[h].state != ETH_TCP_CLOSED))
    {
        v = Eth_Tcp_Step5Ack(t, seg);
    }
    /* Step 6: URG - no-op. */
    if ((v == ETH_TCP_STEP_CONTINUE) && (Eth_Tcp_Conns[h].state != ETH_TCP_CLOSED))
    {
        v = Eth_Tcp_Step7Text(t, seg, &ackOwed);
    }
    if ((v == ETH_TCP_STEP_CONTINUE) && (Eth_Tcp_Conns[h].state != ETH_TCP_CLOSED))
    {
        (void)Eth_Tcp_Step8Fin(t, seg, &ackOwed);
    }

    /* One acknowledgement at most, unless output already carried it. */
    if (ackOwed && (Eth_Tcp_Conns[h].state != ETH_TCP_CLOSED))
    {
        if ((t->sndNxt == sndNxtBefore) || ((seg->flags & (uint8_t)ETH_TCP_FLAG_FIN) != 0U))
        {
            (void)Eth_Tcp_EmitAck(t);
        }
    }
}

/* ====================================================================== */
/* Public interface                                                        */
/* ====================================================================== */

void Eth_Tcp_Init(void)
{
    uint32_t          i;
    Eth_Tcp_StatsType zero = { 0 };

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        Eth_Tcp_ResetTcb((Eth_Tcp_ConnType)i);
    }
    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_LISTENERS; i++)
    {
        Eth_Tcp_Listeners[i].port     = 0U;
        Eth_Tcp_Listeners[i].callback = NULL;
    }
    Eth_TcpStats = zero;
}

Eth_ReturnType Eth_Tcp_Listen(uint16_t port, Eth_Tcp_EventCallbackType callback)
{
    Eth_ReturnType ret;
    uint32_t       i;

    if ((port == 0U) || (callback == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_Tcp_FindListener(port) != NULL)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        ret = ETH_E_NO_BUFFER;
        for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_LISTENERS; i++)
        {
            if (Eth_Tcp_Listeners[i].port == 0U)
            {
                Eth_Tcp_Listeners[i].callback = callback;
                Eth_Tcp_Listeners[i].port     = port;
                ret = ETH_OK;
                break;
            }
        }
    }

    return ret;
}

/* cppcheck-suppress unusedFunction ; published in Eth_Tcp.h. The demo
 * application never stops listening; a real one will. */
Eth_ReturnType Eth_Tcp_Unlisten(uint16_t port)
{
    Eth_ReturnType        ret;
    Eth_Tcp_ListenerType *l = Eth_Tcp_FindListener(port);

    if ((port == 0U) || (l == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        l->port     = 0U;
        l->callback = NULL;
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Tcp_Connect(Eth_Ipv4AddrType          ip,
                               uint16_t                  port,
                               Eth_Tcp_EventCallbackType callback,
                               Eth_Tcp_ConnType         *conn)
{
    Eth_ReturnType   ret;
    Eth_Tcp_TcbType *t;
    Eth_MacAddrType  mac;
    Eth_Ipv4AddrType nextHop = 0UL;

    if ((port == 0U) || (callback == NULL) || (conn == NULL) || (ip == 0UL) ||
        Eth_Ipv4_IsBroadcastDst(ip))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_Ipv4_NextHop(ip, &nextHop) != ETH_OK)
    {
        ret = ETH_E_NO_ROUTE;   /* Off-subnet with no gateway, or no address yet. */
    }
    else if (Eth_Arp_Lookup(nextHop, &mac) != ETH_OK)
    {
        /* The peer's hardware address - or the gateway's, for a peer
         * beyond it - is captured here and kept with the connection. */
        (void)Eth_Arp_SendRequest(nextHop);
        ret = ETH_E_NO_DATA;
    }
    else
    {
        t = Eth_Tcp_AllocTcb();
        if (t == NULL)
        {
            ret = ETH_E_NO_BUFFER;
        }
        else
        {
            /* Ephemeral port from the dynamic range, skipping any in use. */
            do
            {
                Eth_Tcp_NextPort = (Eth_Tcp_NextPort == 65535U) ? 49152U : (uint16_t)(Eth_Tcp_NextPort + 1U);
            } while (Eth_Tcp_FindByTuple(ip, port, Eth_Tcp_NextPort) != NULL);

            t->localPort  = Eth_Tcp_NextPort;
            t->remotePort = port;
            t->remoteIp   = ip;
            t->remoteMac  = mac;
            t->callback   = callback;
            t->iss        = Eth_Tcp_NewIsn();
            t->sndUna     = t->iss;
            t->sndNxt     = t->iss + 1UL;
            t->sndMax     = t->iss + 1UL;
            t->rcvNxt     = 0UL;
            t->sndMss     = (uint32_t)ETH_TCP_DEFAULT_MSS;
            t->cwnd       = Eth_Tcp_InitialCwnd(t->sndMss);
            t->ssthresh   = ETH_TCP_WINDOW_MAX;
            t->lastRxMs   = Eth_Tcp_Now();

            if (Eth_Tcp_EmitSyn(t, false) == ETH_OK)
            {
                t->state = ETH_TCP_SYN_SENT;
                Eth_Tcp_StartRto(t);
                *conn = Eth_Tcp_Handle(t);
                ret = ETH_OK;
            }
            else
            {
                Eth_Tcp_ResetTcb(Eth_Tcp_Handle(t));
                ret = ETH_E_NO_BUFFER;
            }
        }
    }

    return ret;
}

Eth_ReturnType Eth_Tcp_Send(Eth_Tcp_ConnType conn, const uint8_t *data, uint16_t length, uint16_t *queued)
{
    Eth_ReturnType   ret;
    Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);
    uint16_t         n = 0U;

    if ((t == NULL) || ((data == NULL) && (length != 0U)))
    {
        ret = ETH_E_PARAM;
    }
    else if (t->finQueued ||
             ((t->state != ETH_TCP_ESTABLISHED) && (t->state != ETH_TCP_CLOSE_WAIT) &&
              (t->state != ETH_TCP_SYN_SENT) && (t->state != ETH_TCP_SYN_RECEIVED)))
    {
        ret = ETH_E_STATE;
    }
    else
    {
        n   = Eth_Tcp_RingPut(&t->sndRing, data, length);
        ret = ETH_OK;
        /* Queued before the handshake completes is legal; it goes out at
         * the first opportunity after ESTABLISHED. */
        Eth_Tcp_Output(t);
    }

    if (queued != NULL)
    {
        *queued = n;
    }

    return ret;
}

Eth_ReturnType Eth_Tcp_Recv(Eth_Tcp_ConnType conn, uint8_t *buffer, uint16_t length, uint16_t *got)
{
    Eth_ReturnType   ret;
    Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);
    uint16_t         n = 0U;
    uint32_t         before;
    uint32_t         after;

    if ((t == NULL) || ((buffer == NULL) && (length != 0U)))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        before = t->rcvWndAdv;
        n      = Eth_Tcp_RingGet(&t->rcvRing, buffer, length);
        after  = Eth_Tcp_RcvWindow(t);
        ret    = ETH_OK;

        /* A window update when the window was closed, or has grown by at
         * least a segment (RFC 9293 3.8.6.2.2); a smaller change rides the
         * next data ACK. Every Recv would otherwise cost the peer an ACK. */
        if ((n > 0U) && (after > before) &&
            ((before == 0UL) || ((after - before) >= Eth_Tcp_SwsThreshold(t))) &&
            ((t->state == ETH_TCP_ESTABLISHED) || (t->state == ETH_TCP_FIN_WAIT_1) ||
             (t->state == ETH_TCP_FIN_WAIT_2)))
        {
            Eth_TcpStats.windowUpdates++;
            (void)Eth_Tcp_EmitAck(t);
        }
    }

    if (got != NULL)
    {
        *got = n;
    }

    return ret;
}

uint16_t Eth_Tcp_SendFree(Eth_Tcp_ConnType conn)
{
    const Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    return (t == NULL) ? 0U : Eth_Tcp_RingFree(&t->sndRing);
}

uint16_t Eth_Tcp_RecvAvailable(Eth_Tcp_ConnType conn)
{
    const Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    return (t == NULL) ? 0U : t->rcvRing.count;
}

Eth_ReturnType Eth_Tcp_Close(Eth_Tcp_ConnType conn)
{
    Eth_ReturnType   ret;
    Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    if ((t == NULL) || t->finQueued)
    {
        ret = ETH_E_STATE;
    }
    else if ((t->state == ETH_TCP_SYN_SENT) || (t->state == ETH_TCP_SYN_RECEIVED))
    {
        /* Nothing established to close; RFC 9293 3.10.2: delete. */
        Eth_Tcp_Release(t, ETH_TCP_EVENT_CLOSED);
        ret = ETH_OK;
    }
    else if ((t->state == ETH_TCP_ESTABLISHED) || (t->state == ETH_TCP_CLOSE_WAIT))
    {
        t->finQueued = true;
        Eth_Tcp_Output(t);      /* The FIN goes now if nothing is queued. */
        ret = ETH_OK;
    }
    else
    {
        ret = ETH_E_STATE;
    }

    return ret;
}

Eth_ReturnType Eth_Tcp_Abort(Eth_Tcp_ConnType conn)
{
    Eth_ReturnType   ret;
    Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    if (t == NULL)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        if ((t->state != ETH_TCP_TIME_WAIT) && (t->state != ETH_TCP_SYN_SENT))
        {
            Eth_Tcp_EmitRst(t);
        }
        Eth_Tcp_ResetTcb(conn);
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Tcp_SetNoDelay(Eth_Tcp_ConnType conn, bool noDelay)
{
    Eth_ReturnType   ret;
    Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    if (t == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        t->noDelay = noDelay;
        if (noDelay)
        {
            Eth_Tcp_Output(t);  /* Anything Nagle was holding goes now. */
        }
        ret = ETH_OK;
    }

    return ret;
}

/* cppcheck-suppress staticFunction ; published in Eth_Tcp.h. The self test
 * is its only caller in this build. */
Eth_Tcp_StateType Eth_Tcp_GetState(Eth_Tcp_ConnType conn)
{
    const Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    return (t == NULL) ? ETH_TCP_CLOSED : t->state;
}

Eth_ReturnType Eth_Tcp_GetInfo(Eth_Tcp_ConnType conn, Eth_Tcp_ConnInfoType *info)
{
    Eth_ReturnType         ret;
    const Eth_Tcp_TcbType *t = Eth_Tcp_Tcb(conn);

    if ((t == NULL) || (info == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        info->state      = t->state;
        info->remoteIp   = t->remoteIp;
        info->remotePort = t->remotePort;
        info->localPort  = t->localPort;
        info->sndUna     = t->sndUna;
        info->sndNxt     = t->sndNxt;
        info->sndWnd     = t->sndWnd;
        info->cwnd       = t->cwnd;
        info->ssthresh   = t->ssthresh;
        info->rcvNxt     = t->rcvNxt;
        info->rcvWnd     = t->rcvWndAdv;
        info->srttMs     = t->srtt8 >> 3;
        info->rttvarMs   = t->rttvar4 >> 2;
        info->rtoMs      = t->rto;
        info->sndMss     = t->sndMss;
        info->sndQueued  = t->sndRing.count;
        info->rcvQueued  = t->rcvRing.count;
        info->retries    = t->retries;
        info->nagle      = !t->noDelay;
        ret = ETH_OK;
    }

    return ret;
}

const Eth_Tcp_StatsType *Eth_Tcp_GetStats(void)
{
    return &Eth_TcpStats;
}

void Eth_Tcp_MainFunction(bool linkUp)
{
    uint32_t         i;
    uint32_t         now = Eth_Tcp_Now();
    Eth_Tcp_TcbType *t;
    uint8_t          probe[ETH_TCP_PROBE_LEN];
    uint32_t         limit;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        t = &Eth_Tcp_Conns[i];

        if (t->state == ETH_TCP_CLOSED)
        {
            /* Free. */
        }
        else if (!linkUp)
        {
            Eth_TcpStats.linkDrops++;
            Eth_Tcp_Release(t, ETH_TCP_EVENT_ABORTED);
        }
        else if ((t->state == ETH_TCP_TIME_WAIT) && Eth_Tcp_Due(now, t->twDeadline))
        {
            Eth_TcpStats.timeWaitExpired++;
            Eth_TcpStats.closedClean++;
            Eth_Tcp_Release(t, ETH_TCP_EVENT_CLOSED);
        }
        else if (t->rtoRunning && Eth_Tcp_Due(now, t->rtoDeadline))
        {
            limit = ((t->state == ETH_TCP_SYN_SENT) || (t->state == ETH_TCP_SYN_RECEIVED))
                    ? (uint32_t)ETH_CFG_TCP_SYN_RETRIES : (uint32_t)ETH_CFG_TCP_MAX_RETRIES;

            if ((uint32_t)t->retries >= limit)
            {
                if (t->state == ETH_TCP_SYN_SENT)
                {
                    Eth_TcpStats.connectFailed++;
                    Eth_Tcp_Release(t, ETH_TCP_EVENT_CONNECT_FAILED);
                }
                else if (t->state == ETH_TCP_SYN_RECEIVED)
                {
                    Eth_TcpStats.aborted++;     /* The application never knew. */
                    Eth_Tcp_EmitRst(t);
                    Eth_Tcp_ResetTcb((Eth_Tcp_ConnType)i);
                }
                else
                {
                    Eth_TcpStats.aborted++;
                    Eth_Tcp_EmitRst(t);
                    Eth_Tcp_Release(t, ETH_TCP_EVENT_ABORTED);
                }
            }
            else
            {
                Eth_Tcp_Retransmit(t);
            }
        }
        else if (t->persistRunning && Eth_Tcp_Due(now, t->persistDeadline))
        {
            /* Zero-window probe: one octet past the window, which the peer
             * answers with its current window even if it discards the
             * octet. Backs off like the RTO, to a ceiling. */
            if ((Eth_Tcp_Unsent(t) > 0UL) && (t->sndWnd == 0UL))
            {
                Eth_Tcp_RingPeek(&t->sndRing, (uint16_t)(Eth_Tcp_FlightSize(t) & 0xFFFFUL), probe, (uint16_t)ETH_TCP_PROBE_LEN);
                (void)Eth_Tcp_Emit(&t->remoteMac, t->remoteIp, t->localPort, t->remotePort,
                                   t->sndNxt, t->rcvNxt, (uint8_t)ETH_TCP_FLAG_ACK,
                                   Eth_Tcp_RcvWindow(t), false, probe, (uint16_t)ETH_TCP_PROBE_LEN);
                Eth_TcpStats.persistProbes++;
                /* The octet is beyond SND.NXT but not past SND.MAX: if the
                 * peer takes it, its ACK is acceptable; if it discards it,
                 * the next segment starts at the same place and carries the
                 * octet again. SND.NXT itself does not move. */
                if (Eth_Tcp_SeqGt(t->sndNxt + 1UL, t->sndMax))
                {
                    t->sndMax = t->sndNxt + 1UL;
                }
                t->persistInterval *= 2UL;
                if (t->persistInterval > (uint32_t)ETH_CFG_TCP_PERSIST_MAX_MS)
                {
                    t->persistInterval = (uint32_t)ETH_CFG_TCP_PERSIST_MAX_MS;
                }
                t->persistDeadline = now + t->persistInterval;
            }
            else
            {
                t->persistRunning = false;
            }
        }
        else
        {
            /* Nothing due. */
        }
    }
}

Eth_ReturnType Eth_Tcp_HandleSegment(const Eth_Net_FrameType *frame, const Eth_Ipv4_HeaderType *ip)
{
    Eth_ReturnType        ret = ETH_OK;
    Eth_Tcp_SegType       seg;
    const uint8_t        *tcp;
    uint32_t              hdrLen;
    uint8_t               doff;
    Eth_Tcp_TcbType            *t;
    const Eth_Tcp_ListenerType *l;
    bool                        dropped = false;

    if ((frame == NULL) || (ip == NULL) || (ip->payload == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (ip->payloadLength < (uint16_t)ETH_TCP_HDR_MIN_LEN)
    {
        Eth_TcpStats.rxBadHeader++;
        ret = ETH_E_PARAM;
    }
    else
    {
        tcp    = ip->payload;
        doff   = (uint8_t)(tcp[ETH_TCP_OFF_DOFF] >> ETH_TCP_DOFF_SHIFT);
        hdrLen = (uint32_t)doff * ETH_TCP_DOFF_UNIT;

        if ((doff < (uint8_t)ETH_TCP_DOFF_MIN) || (hdrLen > (uint32_t)ip->payloadLength))
        {
            Eth_TcpStats.rxBadHeader++;
            ret = ETH_E_PARAM;
        }
        else if (Eth_Net_PseudoChecksum(ip->src, ip->dst, (uint8_t)ETH_TCP_PROTOCOL,
                                        tcp, ip->payloadLength) != 0U)
        {
            Eth_TcpStats.rxBadSum++;
            ret = ETH_E_PARAM;
        }
        else
        {
            seg.srcPort = Eth_Net_ReadBe16(&tcp[ETH_TCP_OFF_SRC_PORT]);
            seg.dstPort = Eth_Net_ReadBe16(&tcp[ETH_TCP_OFF_DST_PORT]);
            seg.seq     = Eth_Net_ReadBe32(&tcp[ETH_TCP_OFF_SEQ]);
            seg.ack     = Eth_Net_ReadBe32(&tcp[ETH_TCP_OFF_ACK]);
            seg.flags   = tcp[ETH_TCP_OFF_FLAGS];
            seg.wnd     = (uint32_t)Eth_Net_ReadBe16(&tcp[ETH_TCP_OFF_WINDOW]);
            seg.data    = &tcp[hdrLen];
            seg.dataLen = (uint32_t)ip->payloadLength - hdrLen;
            seg.segLen  = seg.dataLen +
                          (((seg.flags & (uint8_t)ETH_TCP_FLAG_SYN) != 0U) ? 1UL : 0UL) +
                          (((seg.flags & (uint8_t)ETH_TCP_FLAG_FIN) != 0U) ? 1UL : 0UL);
            seg.mss     = ((seg.flags & (uint8_t)ETH_TCP_FLAG_SYN) != 0U) ? Eth_Tcp_ParseMss(tcp, hdrLen) : 0UL;
            seg.srcIp   = ip->src;
            seg.srcMac  = frame->src;

            Eth_TcpStats.rxSegments++;

#if (ETH_CFG_TCP_TEST_HOOKS != 0)
#if (ETH_CFG_TCP_SELFTEST != 0)
            if (!Eth_Tcp_CaptureOn)
#endif
            {
                t = Eth_Tcp_FindByTuple(seg.srcIp, seg.srcPort, seg.dstPort);
                Eth_Tcp_TraceAdd(false, seg.srcPort, seg.seq, seg.ack, seg.flags, seg.wnd, seg.dataLen,
                                 (uint8_t)((t != NULL) ? t->state : ETH_TCP_CLOSED));
            }
#endif

#if (ETH_CFG_TCP_TEST_HOOKS != 0)
            if (Eth_Tcp_DropRxModulo != 0U)
            {
                Eth_Tcp_DropRxCounter++;
                if ((Eth_Tcp_DropRxCounter % Eth_Tcp_DropRxModulo) == 0UL)
                {
                    Eth_TcpStats.testDroppedRx++;
                    dropped = true;
                }
            }
#endif
            if (!dropped)
            {
                t = Eth_Tcp_FindByTuple(seg.srcIp, seg.srcPort, seg.dstPort);

                if (t != NULL)
                {
                    if (t->state == ETH_TCP_SYN_SENT)
                    {
                        Eth_Tcp_InSynSent(t, &seg);
                    }
                    else if ((t->state == ETH_TCP_SYN_RECEIVED) &&
                             ((seg.flags & (uint8_t)(ETH_TCP_FLAG_SYN | ETH_TCP_FLAG_ACK)) == (uint8_t)ETH_TCP_FLAG_SYN) &&
                             (seg.seq == t->irs))
                    {
                        /* The peer's SYN again: our SYN-ACK was lost. */
                        Eth_TcpStats.synAckResent++;
                        (void)Eth_Tcp_EmitSyn(t, true);
                    }
                    else
                    {
                        Eth_Tcp_InConnection(t, &seg);
                    }
                }
                else
                {
                    l = Eth_Tcp_FindListener(seg.dstPort);
                    if (l != NULL)
                    {
                        Eth_Tcp_InListen(&seg, l);
                    }
                    else if ((seg.flags & (uint8_t)ETH_TCP_FLAG_RST) == 0U)
                    {
                        Eth_Tcp_EmitRstFor(&seg);
                    }
                    else
                    {
                        /* A RST for nothing: dropped. */
                    }
                }
            }
        }
    }

    return ret;
}

#if (ETH_CFG_TCP_TEST_HOOKS != 0)
void Eth_Tcp_TestSetDrop(uint16_t txModulo, uint16_t rxModulo)
{
    Eth_Tcp_DropTxModulo  = txModulo;
    Eth_Tcp_DropRxModulo  = rxModulo;
    Eth_Tcp_DropTxCounter = 0UL;
    Eth_Tcp_DropRxCounter = 0UL;
}

/* cppcheck-suppress unusedFunction ; published in Eth_Tcp.h as a test hook
 * for an external test driver. The self test moves the same clock through
 * its own helper so that it builds with the hooks compiled out. */
void Eth_Tcp_TestAdvanceClock(uint32_t deltaMs)
{
    Eth_Tcp_ClockOffset += deltaMs;
}

bool Eth_Tcp_TestGetTrace(uint32_t back, Eth_Tcp_TraceType *out)
{
    bool     ok = false;
    uint32_t idx;

    if ((out != NULL) && (back < Eth_Tcp_TraceCount))
    {
        idx  = (Eth_Tcp_TraceHead + (uint32_t)ETH_TCP_TRACE_DEPTH - 1UL - back) % (uint32_t)ETH_TCP_TRACE_DEPTH;
        *out = Eth_Tcp_Trace[idx];
        ok   = true;
    }

    return ok;
}
#endif

/* ====================================================================== */
/* Self test - Tier A of doc/tcp-design.html, numbered as there            */
/* ====================================================================== */
#if (ETH_CFG_TCP_SELFTEST != 0)

#define ETH_TCP_T_PEER_IP    (0xC0000201UL)
#define ETH_TCP_T_PEER_PORT  (40000U)
#define ETH_TCP_T_PORT       (54320U)
#define ETH_TCP_T_IRS        (1000UL)

static uint8_t          Eth_Tcp_TBuf[ETH_TCP_EMIT_MAX];
static uint32_t         Eth_Tcp_TEvents[8];
static Eth_Tcp_ConnType Eth_Tcp_TLastConn;

/** \brief Move the clock forward; timers see it on the next MainFunction. */
static void Eth_Tcp_TAdvance(uint32_t deltaMs)
{
    Eth_Tcp_ClockOffset += deltaMs;
}

static void Eth_Tcp_TCallback(Eth_Tcp_ConnType conn, Eth_Tcp_EventType ev)
{
    if ((uint32_t)ev < 8UL)
    {
        Eth_Tcp_TEvents[(uint32_t)ev]++;
    }
    Eth_Tcp_TLastConn = conn;
}

/** \brief Feed one synthetic segment from the test peer. */
static void Eth_Tcp_TFeed(uint16_t dstPort, uint16_t srcPort, uint32_t seq, uint32_t ack,
                          uint8_t flags, uint32_t wnd, const uint8_t *data, uint16_t dataLen,
                          uint8_t doff, bool goodSum, uint32_t mss)
{
    Eth_Net_FrameType   frame;
    Eth_Ipv4_HeaderType ip;
    uint16_t            hdr = (uint16_t)((uint16_t)doff * (uint16_t)ETH_TCP_DOFF_UNIT);
    uint16_t            tcpLen;
    uint16_t            sum;
    uint32_t            i;

    if (hdr < (uint16_t)ETH_TCP_HDR_MIN_LEN)
    {
        hdr = (uint16_t)ETH_TCP_HDR_MIN_LEN;
    }
    tcpLen = (uint16_t)(hdr + dataLen);

    for (i = 0UL; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
    {
        frame.src.octet[i] = 0U;
        frame.dst.octet[i] = 0U;
    }
    frame.src.octet[0] = 0x02U;
    frame.src.octet[5] = 0x77U;

    Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_SRC_PORT], srcPort);
    Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_DST_PORT], dstPort);
    Eth_Net_WriteBe32(&Eth_Tcp_TBuf[ETH_TCP_OFF_SEQ], seq);
    Eth_Net_WriteBe32(&Eth_Tcp_TBuf[ETH_TCP_OFF_ACK], ack);
    Eth_Tcp_TBuf[ETH_TCP_OFF_DOFF]  = (uint8_t)(doff << ETH_TCP_DOFF_SHIFT);
    Eth_Tcp_TBuf[ETH_TCP_OFF_FLAGS] = flags;
    Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_WINDOW], (uint16_t)wnd);
    Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_CHECKSUM], 0U);
    Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_URGENT], 0U);
    for (i = (uint32_t)ETH_TCP_HDR_MIN_LEN; i < (uint32_t)hdr; i++)
    {
        Eth_Tcp_TBuf[i] = (uint8_t)ETH_TCP_OPT_NOP;
    }
    if ((mss != 0UL) && (hdr >= (uint16_t)ETH_TCP_HDR_WITH_MSS_LEN))
    {
        Eth_Tcp_TBuf[ETH_TCP_OFF_OPTIONS]      = (uint8_t)ETH_TCP_OPT_MSS;
        Eth_Tcp_TBuf[ETH_TCP_OFF_OPTIONS + 1U] = (uint8_t)ETH_TCP_OPT_MSS_LEN;
        Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_OPTIONS + 2U], (uint16_t)mss);
    }
    for (i = 0UL; i < (uint32_t)dataLen; i++)
    {
        Eth_Tcp_TBuf[(uint32_t)hdr + i] = data[i];
    }

    sum = Eth_Net_PseudoChecksum((Eth_Ipv4AddrType)ETH_TCP_T_PEER_IP, Eth_Net_GetIpAddress(),
                                 (uint8_t)ETH_TCP_PROTOCOL, Eth_Tcp_TBuf, tcpLen);
    if (!goodSum)
    {
        sum ^= 0x0101U;
    }
    Eth_Net_WriteBe16(&Eth_Tcp_TBuf[ETH_TCP_OFF_CHECKSUM], sum);

    frame.etherType     = (uint16_t)ETH_ETHERTYPE_IPV4;
    frame.payload       = Eth_Tcp_TBuf;
    frame.payloadLength = tcpLen;
    ip.headerLength     = (uint8_t)ETH_IPV4_HDR_MIN_LEN;
    ip.ttl              = (uint8_t)ETH_IPV4_DEFAULT_TTL;
    ip.protocol         = (uint8_t)ETH_TCP_PROTOCOL;
    ip.totalLength      = (uint16_t)((uint16_t)ETH_IPV4_HDR_MIN_LEN + tcpLen);
    ip.identification   = 0U;
    ip.src              = (Eth_Ipv4AddrType)ETH_TCP_T_PEER_IP;
    ip.dst              = Eth_Net_GetIpAddress();
    ip.payload          = Eth_Tcp_TBuf;
    ip.payloadLength    = tcpLen;

    (void)Eth_Tcp_HandleSegment(&frame, &ip);
}

static uint8_t  Eth_Tcp_CapFlags(void)   { return Eth_Tcp_Capture[ETH_TCP_OFF_FLAGS]; }
static uint32_t Eth_Tcp_CapSeq(void)     { return Eth_Net_ReadBe32(&Eth_Tcp_Capture[ETH_TCP_OFF_SEQ]); }
static uint32_t Eth_Tcp_CapAck(void)     { return Eth_Net_ReadBe32(&Eth_Tcp_Capture[ETH_TCP_OFF_ACK]); }
static uint8_t  Eth_Tcp_CapDoff(void)    { return (uint8_t)(Eth_Tcp_Capture[ETH_TCP_OFF_DOFF] >> ETH_TCP_DOFF_SHIFT); }
static uint32_t Eth_Tcp_CapWnd(void)     { return (uint32_t)Eth_Net_ReadBe16(&Eth_Tcp_Capture[ETH_TCP_OFF_WINDOW]); }
static uint32_t Eth_Tcp_CapDataLen(void) { return Eth_Tcp_CaptureLen - ((uint32_t)Eth_Tcp_CapDoff() * ETH_TCP_DOFF_UNIT); }
static uint32_t Eth_Tcp_CapMss(void)
{
    return (Eth_Tcp_CapDoff() >= 6U) ? Eth_Tcp_ParseMss(Eth_Tcp_Capture, (uint32_t)Eth_Tcp_CapDoff() * ETH_TCP_DOFF_UNIT) : 0UL;
}
static bool Eth_Tcp_CapSumOk(void)
{
    return (Eth_Net_PseudoChecksum(Eth_Net_GetIpAddress(), Eth_Tcp_CaptureDstIp,
                                   (uint8_t)ETH_TCP_PROTOCOL, Eth_Tcp_Capture,
                                   (uint16_t)Eth_Tcp_CaptureLen) == 0U);
}

/** \brief Bring a passive connection to ESTABLISHED; returns our ISS. */
static uint32_t Eth_Tcp_TOpenPassive(uint16_t peerPort, uint32_t irs, uint32_t peerMss)
{
    uint32_t iss;

    Eth_Tcp_TFeed((uint16_t)ETH_TCP_T_PORT, peerPort, irs, 0UL, (uint8_t)ETH_TCP_FLAG_SYN, 8192UL,
                  NULL, 0U, (peerMss != 0UL) ? 6U : 5U, true, peerMss);
    iss = Eth_Tcp_CapSeq();
    Eth_Tcp_TFeed((uint16_t)ETH_TCP_T_PORT, peerPort, irs + 1UL, iss + 1UL, (uint8_t)ETH_TCP_FLAG_ACK, 8192UL,
                  NULL, 0U, 5U, true, 0UL);

    return iss;
}

/** \brief Put a block into SYN-SENT directly, as Connect() would. */
static Eth_Tcp_ConnType Eth_Tcp_TOpenActive(uint16_t localPort, uint32_t iss)
{
    Eth_Tcp_TcbType *tt = Eth_Tcp_AllocTcb();
    uint32_t k;

    tt->localPort  = localPort;
    tt->remotePort = (uint16_t)ETH_TCP_T_PEER_PORT;
    tt->remoteIp   = (Eth_Ipv4AddrType)ETH_TCP_T_PEER_IP;
    for (k = 0UL; k < (uint32_t)ETH_MAC_ADDR_LEN; k++)
    {
        tt->remoteMac.octet[k] = 0U;
    }
    tt->callback = &Eth_Tcp_TCallback;
    tt->iss      = iss;
    tt->sndUna   = iss;
    tt->sndNxt   = iss + 1UL;
    tt->sndMax   = iss + 1UL;
    tt->cwnd     = Eth_Tcp_InitialCwnd(536UL);
    tt->ssthresh = ETH_TCP_WINDOW_MAX;
    (void)Eth_Tcp_EmitSyn(tt, false);
    tt->state = ETH_TCP_SYN_SENT;
    Eth_Tcp_StartRto(tt);

    return Eth_Tcp_Handle(tt);
}

Eth_ReturnType Eth_Tcp_SelfTest(uint32_t *failedCase)
{
    Eth_ReturnType       ret;
    uint32_t             failed = 0UL;
    uint32_t             iss = 0UL;
    uint32_t             caps;
    uint32_t             i;
    uint32_t             k;
    uint32_t             busy = 0UL;
    uint16_t             n;
    Eth_Tcp_ConnType     c = ETH_TCP_CONN_NONE;
    Eth_Tcp_ConnType     c2;
    Eth_Tcp_ConnInfoType info;
    Eth_Tcp_TcbType     *tt;
    static uint8_t       big[ETH_CFG_TCP_SND_BUF];
    static uint8_t       rx[ETH_CFG_TCP_RCV_BUF];
    const uint8_t        SYN     = (uint8_t)ETH_TCP_FLAG_SYN;
    const uint8_t        ACK     = (uint8_t)ETH_TCP_FLAG_ACK;
    const uint8_t        SYN_ACK = (uint8_t)(ETH_TCP_FLAG_SYN | ETH_TCP_FLAG_ACK);
    const uint8_t        FIN_ACK = (uint8_t)(ETH_TCP_FLAG_FIN | ETH_TCP_FLAG_ACK);
    const uint8_t        PSH_ACK = (uint8_t)(ETH_TCP_FLAG_PSH | ETH_TCP_FLAG_ACK);
    const uint8_t        RST     = (uint8_t)ETH_TCP_FLAG_RST;
    const uint16_t       P       = (uint16_t)ETH_TCP_T_PORT;
    const uint16_t       PP      = (uint16_t)ETH_TCP_T_PEER_PORT;
    const uint32_t       IRS     = ETH_TCP_T_IRS;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_SND_BUF; i++)
    {
        big[i] = (uint8_t)(i * 7UL);
    }
    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        if (Eth_Tcp_Conns[i].state != ETH_TCP_CLOSED) { busy++; }
    }
    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_LISTENERS; i++)
    {
        if (Eth_Tcp_Listeners[i].port != 0U) { busy++; }
    }

    if (busy != 0UL)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        Eth_Tcp_Init();
        for (i = 0UL; i < 8UL; i++) { Eth_Tcp_TEvents[i] = 0UL; }
        Eth_Tcp_CaptureOn    = true;
        Eth_Tcp_CaptureCount = 0UL;
        Eth_Tcp_ClockOffset  = 0UL;
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
        Eth_Tcp_TestSetDrop(0U, 0U);
#endif

        /* ---- A21 (spike regression, condensed): listen; SYN with MSS
         * 1400 -> SYN-ACK acknowledging IRS+1, carrying our MSS, checksum
         * verifying from the peer's side; ACK -> ESTABLISHED + ACCEPTED. */
        if (Eth_Tcp_Listen(P, &Eth_Tcp_TCallback) != ETH_OK) { failed = 21UL; }
        if (failed == 0UL)
        {
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, IRS, 0UL, SYN, 8192UL, NULL, 0U, 6U, true, 1400UL);
            iss = Eth_Tcp_CapSeq();
            if ((Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapFlags() != SYN_ACK) ||
                (Eth_Tcp_CapAck() != (IRS + 1UL)) || (Eth_Tcp_CapMss() != (uint32_t)ETH_CFG_TCP_MSS) ||
                !Eth_Tcp_CapSumOk())
            {
                failed = 21UL;
            }
        }
        if (failed == 0UL)
        {
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, iss + 1UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            c = Eth_Tcp_TLastConn;
            if ((Eth_Tcp_GetState(c) != ETH_TCP_ESTABLISHED) || (Eth_Tcp_TEvents[ETH_TCP_EVENT_ACCEPTED] != 1UL))
            {
                failed = 21UL;
            }
        }

        /* ---- A16: MSS negotiation: the peer said 1400. */
        if (failed == 0UL)
        {
            (void)Eth_Tcp_GetInfo(c, &info);
            if (info.sndMss != 1400UL) { failed = 16UL; }
        }

        /* ---- A8 / A9: sliding window and partial ACK. IW at MSS 1400 is
         * 4380 -> three full segments before any ACK. Then an ACK of 2100
         * frees exactly 2100 ring octets. */
        if (failed == 0UL)
        {
            caps = Eth_Tcp_CaptureCount;
            (void)Eth_Tcp_Send(c, big, 4200U, &n);
            (void)Eth_Tcp_GetInfo(c, &info);
            if ((n != 4200U) || (Eth_Tcp_CaptureCount != (caps + 3UL)) || (info.sndNxt != (iss + 1UL + 4200UL)))
            {
                failed = 8UL;
            }
        }
        if (failed == 0UL)
        {
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, iss + 1UL + 2100UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            (void)Eth_Tcp_GetInfo(c, &info);
            if ((info.sndUna != (iss + 1UL + 2100UL)) || (info.sndQueued != 2100U) ||
                (Eth_Tcp_TEvents[ETH_TCP_EVENT_SENT] != 1UL))
            {
                failed = 9UL;
            }
        }

        /* ---- A4 / A7: RTO and Karn. Advance past the RTO: the segment at
         * SND.UNA is re-emitted with the same sequence number, the RTO has
         * doubled; ACKing it produces no RTT sample. */
        if (failed == 0UL)
        {
            uint32_t rtoBefore;
            (void)Eth_Tcp_GetInfo(c, &info);
            rtoBefore = info.rtoMs;
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TAdvance(rtoBefore + 10UL);
            Eth_Tcp_MainFunction(true);
            (void)Eth_Tcp_GetInfo(c, &info);
            if ((Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapSeq() != (iss + 1UL + 2100UL)) ||
                (info.rtoMs != Eth_Tcp_ClampRto(rtoBefore * 2UL)) || (info.retries != 1U) ||
                (Eth_TcpStats.retransmits != 1UL) || (Eth_Tcp_CapDataLen() != 1400UL))
            {
                failed = 4UL;
            }
        }
        if (failed == 0UL)
        {
            uint32_t srttBefore;
            (void)Eth_Tcp_GetInfo(c, &info);
            srttBefore = info.srttMs;
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, iss + 1UL + 3500UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            (void)Eth_Tcp_GetInfo(c, &info);
            if ((info.srttMs != srttBefore) || (info.sndUna != (iss + 1UL + 3500UL)) || (info.retries != 0U))
            {
                failed = 7UL;
            }
        }

        /* ---- A6: RTO arithmetic against hand-computed RFC 6298 values.
         * R=100: SRTT 100, RTTVAR 50 -> srtt8 800, rttvar4 200, RTO 300
         * clamped to the 1000 floor. R=200: RTTVAR = 37.5+25 = 62.5 -> 250,
         * SRTT = 87.5+25 = 112.5 -> 900. R=2000: rttvar4 = 250-62+1887 =
         * 2075... integer: 250 - 62 = 188; |2000-112| = 1888; 188+1888 =
         * 2076. srtt8 = 900 - 112 + 2000 = 2788. RTO = 348 + 2076 = 2424. */
        if (failed == 0UL)
        {
            tt = Eth_Tcp_Tcb(c);
            tt->srtt8 = 0UL; tt->rttvar4 = 0UL; tt->rttValid = false;
            Eth_Tcp_RttSample(tt, 100UL);
            if ((tt->srtt8 != 800UL) || (tt->rttvar4 != 200UL) || (tt->rto != (uint32_t)ETH_CFG_TCP_RTO_MIN_MS)) { failed = 6UL; }
            Eth_Tcp_RttSample(tt, 200UL);
            if ((tt->srtt8 != 900UL) || (tt->rttvar4 != 250UL)) { failed = 6UL; }
            Eth_Tcp_RttSample(tt, 2000UL);
            if ((tt->srtt8 != 2788UL) || (tt->rttvar4 != 2076UL) || (tt->rto != 2424UL)) { failed = 6UL; }
            tt->rto = (uint32_t)ETH_CFG_TCP_RTO_INITIAL_MS;
        }

        /* ---- A13: fast retransmit on three duplicate ACKs. */
        if (failed == 0UL)
        {
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, iss + 1UL + 4200UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            (void)Eth_Tcp_Send(c, big, 2800U, &n);
            (void)Eth_Tcp_GetInfo(c, &info);
            caps = Eth_Tcp_CaptureCount;
            for (k = 0UL; k < 3UL; k++)
            {
                Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndUna, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            }
            if ((Eth_TcpStats.fastRetransmits != 1UL) || (Eth_Tcp_CaptureCount < (caps + 1UL)) ||
                (Eth_Tcp_CapSeq() != info.sndUna) || (Eth_TcpStats.dupAcksRx != 3UL))
            {
                failed = 13UL;
            }
            (void)Eth_Tcp_GetInfo(c, &info);
            if (info.cwnd != (info.ssthresh + (3UL * info.sndMss))) { failed = 13UL; }
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
        }

        /* ---- A14: slow start into congestion avoidance. */
        if (failed == 0UL)
        {
            tt = Eth_Tcp_Tcb(c);
            tt->cwnd = 1400UL; tt->ssthresh = 4200UL; tt->sndWnd = 65535UL;
            (void)Eth_Tcp_Send(c, big, 1400U, NULL);
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if (tt->cwnd != 2800UL) { failed = 14UL; }
            (void)Eth_Tcp_Send(c, big, 2800U, NULL);
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if (tt->cwnd != 4200UL) { failed = 14UL; }
            (void)Eth_Tcp_Send(c, big, 1400U, NULL);
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if (tt->cwnd != (4200UL + ((1400UL * 1400UL) / 4200UL))) { failed = 14UL; }
        }

        /* ---- A15: Nagle holds a partial segment while data is in flight,
         * releases it on ACK; NoDelay sends at once. */
        if (failed == 0UL)
        {
            (void)Eth_Tcp_Send(c, big, 100U, NULL);
            caps = Eth_Tcp_CaptureCount;
            (void)Eth_Tcp_Send(c, big, 50U, NULL);
            if (Eth_Tcp_CaptureCount != caps) { failed = 15UL; }
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndUna + 100UL, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapDataLen() != 50UL)) { failed = 15UL; }
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            (void)Eth_Tcp_SetNoDelay(c, true);
            (void)Eth_Tcp_Send(c, big, 100U, NULL);
            caps = Eth_Tcp_CaptureCount;
            (void)Eth_Tcp_Send(c, big, 50U, NULL);
            if (Eth_Tcp_CaptureCount != (caps + 1UL)) { failed = 15UL; }
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            (void)Eth_Tcp_SetNoDelay(c, false);
        }

        /* ---- A12: out of order. Segment two before segment one. */
        if (failed == 0UL)
        {
            (void)Eth_Tcp_GetInfo(c, &info);
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, IRS + 1UL + 100UL, info.sndNxt, PSH_ACK, 65535UL, &big[100], 100U, 5U, true, 0UL);
            if ((Eth_TcpStats.rxOooHeld != 1UL) || (Eth_Tcp_CaptureCount != (caps + 1UL)) ||
                (Eth_Tcp_CapAck() != (IRS + 1UL)) || (Eth_TcpStats.dupAcksTx != 1UL) ||
                (Eth_Tcp_CapWnd() != ((uint32_t)ETH_CFG_TCP_RCV_BUF - 100UL)))
            {
                failed = 12UL;
            }
            Eth_Tcp_TFeed(P, PP, IRS + 1UL, info.sndNxt, PSH_ACK, 65535UL, &big[0], 100U, 5U, true, 0UL);
            (void)Eth_Tcp_Recv(c, rx, 300U, &n);
            if ((Eth_TcpStats.rxOooMerged != 1UL) || (n != 200U) || (Eth_Tcp_CapAck() != (IRS + 1UL + 200UL)))
            {
                failed = 12UL;
            }
            for (i = 0UL; (i < 200UL) && (failed == 0UL); i++)
            {
                if (rx[i] != big[i]) { failed = 12UL; }
            }
        }

        /* ---- A10: the receiver window follows the ring. */
        if (failed == 0UL)
        {
            uint32_t seq = IRS + 1UL + 200UL;
            (void)Eth_Tcp_GetInfo(c, &info);
            for (k = 0UL; k < (((uint32_t)ETH_CFG_TCP_RCV_BUF / 1000UL) + 1UL); k++)
            {
                Eth_Tcp_TFeed(P, PP, seq, info.sndNxt, PSH_ACK, 65535UL, big, 1000U, 5U, true, 0UL);
                seq += 1000UL;
            }
            if (Eth_Tcp_CapWnd() != 0UL) { failed = 10UL; }
            caps = Eth_Tcp_CaptureCount;
            (void)Eth_Tcp_Recv(c, rx, (uint16_t)ETH_CFG_TCP_RCV_BUF, &n);
            if ((Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapWnd() == 0UL) ||
                (Eth_TcpStats.windowUpdates != 1UL))
            {
                failed = 10UL;
            }
        }

        /* ---- A11: persist. Peer window 0 with data queued: probe after
         * the interval; window opens: data flows. */
        if (failed == 0UL)
        {
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, info.rcvNxt, info.sndNxt, ACK, 0UL, NULL, 0U, 5U, true, 0UL);
            caps = Eth_Tcp_CaptureCount;
            (void)Eth_Tcp_Send(c, big, 300U, NULL);
            if (Eth_Tcp_CaptureCount != caps) { failed = 11UL; }
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TAdvance(info.rtoMs + 10UL);
            Eth_Tcp_MainFunction(true);
            if ((Eth_TcpStats.persistProbes != 1UL) || (Eth_Tcp_CaptureCount != (caps + 1UL)) ||
                (Eth_Tcp_CapDataLen() != (uint32_t)ETH_TCP_PROBE_LEN))
            {
                failed = 11UL;
            }
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, info.rcvNxt, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapDataLen() != 300UL)) { failed = 11UL; }
            (void)Eth_Tcp_GetInfo(c, &info);
            Eth_Tcp_TFeed(P, PP, info.rcvNxt, info.sndNxt, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
        }

        /* ---- A2 / A19: active close through FIN-WAIT-1, FIN-WAIT-2,
         * TIME-WAIT; a duplicate FIN in TIME-WAIT re-ACKed; 2·MSL -> CLOSED. */
        if (failed == 0UL)
        {
            (void)Eth_Tcp_GetInfo(c, &info);
            caps = Eth_Tcp_CaptureCount;
            if ((Eth_Tcp_Close(c) != ETH_OK) || (Eth_Tcp_GetState(c) != ETH_TCP_FIN_WAIT_1) ||
                (Eth_Tcp_CaptureCount != (caps + 1UL)) || ((Eth_Tcp_CapFlags() & (uint8_t)ETH_TCP_FLAG_FIN) == 0U))
            {
                failed = 2UL;
            }
            Eth_Tcp_TFeed(P, PP, info.rcvNxt, info.sndNxt + 1UL, ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if (Eth_Tcp_GetState(c) != ETH_TCP_FIN_WAIT_2) { failed = 2UL; }
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, info.rcvNxt, info.sndNxt + 1UL, FIN_ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_TIME_WAIT) || (Eth_Tcp_CaptureCount != (caps + 1UL)) ||
                (Eth_Tcp_CapAck() != (info.rcvNxt + 1UL)))
            {
                failed = 2UL;
            }
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, info.rcvNxt, info.sndNxt + 1UL, FIN_ACK, 65535UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_TIME_WAIT) || (Eth_Tcp_CaptureCount != (caps + 1UL))) { failed = 19UL; }
            Eth_Tcp_TAdvance((2UL * (uint32_t)ETH_CFG_TCP_MSL_MS) + 10UL);
            Eth_Tcp_MainFunction(true);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_CLOSED) || (Eth_Tcp_TEvents[ETH_TCP_EVENT_CLOSED] != 1UL) ||
                (Eth_TcpStats.timeWaitExpired != 1UL))
            {
                failed = 2UL;
            }
        }

        /* ---- A3: simultaneous close. */
        if (failed == 0UL)
        {
            iss = Eth_Tcp_TOpenPassive(PP, 5000UL, 0UL);
            c = Eth_Tcp_TLastConn;
            (void)Eth_Tcp_Close(c);
            Eth_Tcp_TFeed(P, PP, 5001UL, iss + 1UL, FIN_ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            if (Eth_Tcp_GetState(c) != ETH_TCP_CLOSING) { failed = 3UL; }
            Eth_Tcp_TFeed(P, PP, 5002UL, iss + 2UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            if (Eth_Tcp_GetState(c) != ETH_TCP_TIME_WAIT) { failed = 3UL; }
            (void)Eth_Tcp_Abort(c);
        }

        /* ---- A1: active open. SYN carries our MSS; SYN-ACK with MSS 1200
         * -> ESTABLISHED, ACK out, CONNECTED, peer MSS applied. */
        if (failed == 0UL)
        {
            c = Eth_Tcp_TOpenActive(50000U, 7000UL);
            if ((Eth_Tcp_CapFlags() != SYN) || (Eth_Tcp_CapMss() != (uint32_t)ETH_CFG_TCP_MSS) || (Eth_Tcp_CapSeq() != 7000UL))
            {
                failed = 1UL;
            }
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(50000U, PP, 9000UL, 7001UL, SYN_ACK, 8192UL, NULL, 0U, 6U, true, 1200UL);
            (void)Eth_Tcp_GetInfo(c, &info);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_ESTABLISHED) || (Eth_Tcp_TEvents[ETH_TCP_EVENT_CONNECTED] != 1UL) ||
                (Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapFlags() != ACK) ||
                (Eth_Tcp_CapAck() != 9001UL) || (info.sndMss != 1200UL) || (info.rcvNxt != 9001UL))
            {
                failed = 1UL;
            }
            (void)Eth_Tcp_Abort(c);
        }

        /* ---- A5: give up on an unanswered SYN after SYN_RETRIES. */
        if (failed == 0UL)
        {
            c = Eth_Tcp_TOpenActive(50001U, 8000UL);
            for (k = 0UL; k <= (uint32_t)ETH_CFG_TCP_SYN_RETRIES; k++)
            {
                (void)Eth_Tcp_GetInfo(c, &info);
                Eth_Tcp_TAdvance(info.rtoMs + 10UL);
                Eth_Tcp_MainFunction(true);
            }
            if ((Eth_Tcp_GetState(c) != ETH_TCP_CLOSED) || (Eth_Tcp_TEvents[ETH_TCP_EVENT_CONNECT_FAILED] != 1UL) ||
                (Eth_TcpStats.connectFailed != 1UL))
            {
                failed = 5UL;
            }
        }

        /* ---- A17 / A18: two independent connections; a third refused. */
        if (failed == 0UL)
        {
            uint32_t s1 = Eth_Tcp_TOpenPassive(PP, 20000UL, 0UL);
            uint32_t s2;
            c  = Eth_Tcp_TLastConn;
            s2 = Eth_Tcp_TOpenPassive((uint16_t)(PP + 1U), 30000UL, 0UL);
            c2 = Eth_Tcp_TLastConn;
            if ((c == c2) || (Eth_Tcp_GetState(c) != ETH_TCP_ESTABLISHED) || (Eth_Tcp_GetState(c2) != ETH_TCP_ESTABLISHED))
            {
                failed = 17UL;
            }
            Eth_Tcp_TFeed(P, PP,                   20001UL, s1 + 1UL, PSH_ACK, 8192UL, &big[0],   10U, 5U, true, 0UL);
            Eth_Tcp_TFeed(P, (uint16_t)(PP + 1U),  30001UL, s2 + 1UL, PSH_ACK, 8192UL, &big[500], 20U, 5U, true, 0UL);
            if ((Eth_Tcp_RecvAvailable(c) != 10U) || (Eth_Tcp_RecvAvailable(c2) != 20U)) { failed = 17UL; }
            if ((uint32_t)ETH_CFG_TCP_MAX_CONNS == 2UL)
            {
                caps = Eth_Tcp_CaptureCount;
                Eth_Tcp_TFeed(P, (uint16_t)(PP + 2U), 40000UL, 0UL, SYN, 8192UL, NULL, 0U, 5U, true, 0UL);
                if ((Eth_TcpStats.refusedBusy != 1UL) || (Eth_Tcp_CaptureCount != (caps + 1UL)) ||
                    ((Eth_Tcp_CapFlags() & RST) == 0U) || (Eth_Tcp_GetState(c) != ETH_TCP_ESTABLISHED))
                {
                    failed = 18UL;
                }
            }
            (void)Eth_Tcp_Abort(c);
            (void)Eth_Tcp_Abort(c2);
        }

        /* ---- A20: sequence wrap. Peer ISN at 2^32 - 100; 300 octets across it. */
        if (failed == 0UL)
        {
            uint32_t peerSeq = 0xFFFFFF9CUL;
            iss = Eth_Tcp_TOpenPassive(PP, peerSeq, 0UL);
            c   = Eth_Tcp_TLastConn;
            tt  = Eth_Tcp_Tcb(c);
            Eth_Tcp_TFeed(P, PP, peerSeq + 1UL,         iss + 1UL, PSH_ACK, 8192UL, &big[0],   150U, 5U, true, 0UL);
            Eth_Tcp_TFeed(P, PP, peerSeq + 1UL + 150UL, iss + 1UL, PSH_ACK, 8192UL, &big[150], 150U, 5U, true, 0UL);
            (void)Eth_Tcp_Recv(c, rx, 300U, &n);
            if ((n != 300U) || (tt->rcvNxt != (uint32_t)(peerSeq + 301UL))) { failed = 20UL; }
            for (i = 0UL; (i < 300UL) && (failed == 0UL); i++)
            {
                if (rx[i] != big[i]) { failed = 20UL; }
            }
            (void)Eth_Tcp_Abort(c);
        }

        /* ---- A22: RST validation, RFC 5961 3.2. Inside the window but not
         * at RCV.NXT: a challenge ACK and the connection lives. At RCV.NXT:
         * the connection is aborted and the application told. */
        if (failed == 0UL)
        {
            uint32_t abortedBefore = Eth_Tcp_TEvents[ETH_TCP_EVENT_ABORTED];
            iss  = Eth_Tcp_TOpenPassive(PP, 60000UL, 0UL);
            c    = Eth_Tcp_TLastConn;
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, 60001UL + 5UL, iss + 1UL, (uint8_t)(RST | ACK), 0UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_ESTABLISHED) || (Eth_Tcp_CaptureCount != (caps + 1UL)) ||
                (Eth_Tcp_CapFlags() != ACK) || (Eth_Tcp_CapAck() != 60001UL) ||
                (Eth_TcpStats.challengeAcks != 1UL) || (Eth_Tcp_TEvents[ETH_TCP_EVENT_ABORTED] != abortedBefore))
            {
                failed = 22UL;
            }
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, 60001UL, iss + 1UL, (uint8_t)(RST | ACK), 0UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_CLOSED) || (Eth_Tcp_CaptureCount != caps) ||
                (Eth_Tcp_TEvents[ETH_TCP_EVENT_ABORTED] != (abortedBefore + 1UL)))
            {
                failed = 22UL;
            }
        }

        /* ---- A23: a RST in TIME-WAIT is ignored, RFC 1337. */
        if (failed == 0UL)
        {
            iss = Eth_Tcp_TOpenPassive(PP, 61000UL, 0UL);
            c   = Eth_Tcp_TLastConn;
            (void)Eth_Tcp_Close(c);
            Eth_Tcp_TFeed(P, PP, 61001UL, iss + 2UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            Eth_Tcp_TFeed(P, PP, 61001UL, iss + 2UL, FIN_ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            if (Eth_Tcp_GetState(c) != ETH_TCP_TIME_WAIT) { failed = 23UL; }
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, 61002UL, iss + 2UL, (uint8_t)(RST | ACK), 0UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_GetState(c) != ETH_TCP_TIME_WAIT) || (Eth_Tcp_CaptureCount != caps)) { failed = 23UL; }
            (void)Eth_Tcp_Abort(c);
        }

        /* ---- Regression: bad checksum and bad data offset dropped in
         * silence; a stray ACK in LISTEN gets <SEQ=SEG.ACK><CTL=RST>. */
        if (failed == 0UL)
        {
            caps = Eth_Tcp_CaptureCount;
            Eth_Tcp_TFeed(P, PP, 1UL, 0UL, SYN, 8192UL, NULL, 0U, 5U, false, 0UL);
            Eth_Tcp_TFeed(P, PP, 1UL, 0UL, SYN, 8192UL, NULL, 0U, 2U, true, 0UL);
            if ((Eth_TcpStats.rxBadSum != 1UL) || (Eth_TcpStats.rxBadHeader != 1UL) || (Eth_Tcp_CaptureCount != caps))
            {
                failed = 21UL;
            }
            Eth_Tcp_TFeed(P, PP, 6000UL, 7777UL, ACK, 8192UL, NULL, 0U, 5U, true, 0UL);
            if ((Eth_Tcp_CaptureCount != (caps + 1UL)) || (Eth_Tcp_CapFlags() != RST) || (Eth_Tcp_CapSeq() != 7777UL))
            {
                failed = 21UL;
            }
        }

        Eth_Tcp_CaptureOn   = false;
        Eth_Tcp_ClockOffset = 0UL;
        Eth_Tcp_Init();
        ret = (failed == 0UL) ? ETH_OK : ETH_E_HARDWARE;
    }

    if (failedCase != NULL)
    {
        *failedCase = failed;
    }

    return ret;
}

#endif /* ETH_CFG_TCP_SELFTEST */

#else /* ETH_CFG_ENABLE_TCP */

typedef int Eth_Tcp_EmptyTranslationUnit;

#endif /* ETH_CFG_ENABLE_TCP */

/** \} */ /* end of eth_tcp */
