/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    main.c
 * \brief   Bring-up application for the FRDM-A-S32K344 Ethernet stack.
 *
 * \details
 * The job of this program is to make the state of the Ethernet stack
 * observable on a board that may have nothing attached to it but a debug
 * probe. It initialises the stack, runs the cable-free loopback self test
 * from doc/TEST_PLAN.md Tier 0.2, and then polls forever.
 *
 * \par Two independent ways to read the result
 * The board carries an OpenSDA virtual COM port (COM5 on the development
 * host), but nothing here depends on it. A console is the first thing to be
 * missing when a board misbehaves - wrong clock, wrong pin, wrong build - so
 * every result is reported twice, by two mechanisms that share no code:
 *
 * -# \ref App_Diag, a file-scope volatile structure. Halt the core in a
 *    debugger, expand the symbol, and every verdict is there: whether
 *    initialisation succeeded, which PHY answered, the current link state,
 *    the loopback verdict and the driver's frame counters. It needs no
 *    peripheral beyond the debug port itself.
 * -# The on-board RGB LED, which needs no debugger at all - only eyes. The
 *    colour code is below.
 *
 * \par LED colour code
 * Exactly one colour is lit at a time; a colour that never changes means the
 * main loop has stopped, which is itself a result worth seeing.
 *
 * | Indication            | Meaning                                        |
 * |-----------------------|------------------------------------------------|
 * | Red, fast (5 Hz)      | Eth_Init() or Eth_Start() failed. The hardware  |
 * |                       | never came up: clock, pads, MII mode or PHY.    |
 * | Red, slow (1 Hz)      | Stack initialised but the loopback self test    |
 * |                       | failed. The driver datapath is broken; nothing  |
 * |                       | involving the cable is worth debugging yet.     |
 * | Blue, slow (1 Hz)     | Running and healthy, link down. Normal with no  |
 * |                       | cable plugged in.                              |
 * | Green, slow (1 Hz)    | Running, self test passed, link up.            |
 * | Dark, or stuck        | The loop is not running. Check the watchdog and |
 * |                       | look for a fault handler.                      |
 *
 * Red is used for both fatal cases on purpose: the two are told apart by
 * blink rate, so the fault class is legible from across a bench, and the
 * exact code is in App_Diag when it matters.
 *
 * \par Board facts used here
 * - RGB LED D16 on PTA29 (red), PTA30 (green), PTA31 (blue), all ACTIVE
 *   HIGH. The part is common anode, which would ordinarily imply active low,
 *   but each cathode is switched by an NPN transistor driven from the MCU
 *   through 10K - so a high pin turns the transistor on and lights the LED.
 * - SIUL2 GPDO bytes are byte-swapped inside each 32-bit word, so pad n is
 *   not at 0x1300 + n. See #APP_GPDO.
 *
 * \note MISRA C:2012 - no dynamic memory, no recursion, all helpers static,
 *       every loop except the deliberate main loop is bounded.
 */

#include <stdint.h>
#include <stdbool.h>

#include "S32K344_Regs.h"

#include "Eth_Types.h"
#include "Eth_If.h"
#include "Eth_Port.h"
#include "Eth_Mac_Eqos.h"
#include "Eth_Net.h"
#include "Eth_Udp.h"
#include "Eth_Tcp.h"
#include "Eth_Dhcp.h"
#include "App_Http.h"
#include "App_Client.h"

/* Board wiring and PHY register numbers. The application is the one layer
 * that is entitled to know both - it is reporting on a specific board. */
#include "Eth_Board.h"
#include "Eth_Phy_Ksz8091_Regs.h"

/**
 * \defgroup app_bringup Bring-up application
 * \brief Initialise the stack, self test it, and make the outcome visible
 *        with and without a debugger.
 * \{
 */

/* ---------------------------------------------------------------------- */
/* LED wiring                                                              */
/* ---------------------------------------------------------------------- */

/** \brief PTA29, red channel of D16. PTA is port 0, so MSCR index == pin. */
#define APP_LED_RED_PAD             (29U)

/** \brief PTA30, green channel of D16. */
#define APP_LED_GREEN_PAD           (30U)

/** \brief PTA31, blue channel of D16. */
#define APP_LED_BLUE_PAD            (31U)

/** \brief Offset of the GPIO Pad Data Output byte array within SIUL2. */
#define APP_SIUL2_GPDO_OFFSET       (0x1300UL)

/**
 * \brief Address of the GPDO byte controlling pad \p pad.
 *
 * \param[in] pad Pad number (port * 32 + pin).
 *
 * \details
 * The output bytes are byte-swapped within each 32-bit word. The reference
 * manual's register map shows it by listing them out of order - offset
 * 0x1300 is GPDO3, 0x1301 is GPDO2, 0x1302 is GPDO1, 0x1303 is GPDO0 - so
 * within each group of four the order reverses:
 *
 *     addr(n) = 0x1300 + (n & ~3) + (3 - (n & 3))
 *
 * PTA29 therefore lands at 0x131E and PTA31 at 0x131C. Treating this as a
 * flat byte array is the classic way to light the wrong LED, or none, while
 * the code looks obviously correct.
 *
 * MISRA deviation: Dir 4.9 (function-like macro) and Rule 11.4 (integer to
 * pointer). Register access on bare metal requires both; the arithmetic is
 * wrapped here once so that no other line in the file repeats it.
 */
#define APP_GPDO(pad)                                                        \
    (*(volatile uint8_t *)((uint32_t)IP_SIUL2_BASE + APP_SIUL2_GPDO_OFFSET + \
                           ((uint32_t)(pad) & ~3UL) +                        \
                           (3UL - ((uint32_t)(pad) & 3UL))))

/* ---------------------------------------------------------------------- */
/* Watchdog                                                                */
/* ---------------------------------------------------------------------- */

/** \brief First word of the SWT register unlock sequence. */
#define APP_SWT_UNLOCK_WORD_1       (0x0000C520UL)

/** \brief Second word of the SWT register unlock sequence. */
#define APP_SWT_UNLOCK_WORD_2       (0x0000D928UL)

/* ---------------------------------------------------------------------- */
/* Loop and blink timing                                                   */
/* ---------------------------------------------------------------------- */

/**
 * \brief Busy-wait inserted at the end of each main loop pass, microseconds.
 *
 * \details
 * This sets how often the receive ring is drained, which is the one thing in
 * the loop with a deadline. #ETH_CFG_RX_RING_LEN buffers hold roughly 486
 * microseconds of back-to-back maximum-length frames at 100 Mbit/s, so a
 * 100 microsecond period leaves about a five-fold margin. Raise it and a
 * single ping still works perfectly while a sustained flood quietly loses
 * frames - which is the worst kind of bug to go looking for later.
 *
 * It is also the tick the LED blink is counted in, so changing it changes
 * the blink rate.
 */
#define APP_TICK_US                 (100UL)

/** \brief Ticks per half blink period at the slow rate: 500 ms, so 1 Hz. */
#define APP_BLINK_SLOW_HALF_TICKS   (5000UL)

/** \brief Ticks per half blink period at the fast rate: 100 ms, so 5 Hz. */
#define APP_BLINK_FAST_HALF_TICKS   (1000UL)

/* ---------------------------------------------------------------------- */
/* Diagnostics                                                             */
/* ---------------------------------------------------------------------- */

/**
 * \brief Signature word marking a valid \ref App_Diag block.
 *
 * \details
 * ASCII "ETH1". Written before anything else runs, so a debugger attaching
 * to a board that faults during initialisation still finds the block and can
 * tell "this structure was never populated" from "this build is not the one
 * I think it is".
 */
#define APP_DIAG_MAGIC              (0x45544831UL)

/**
 * \brief The verdict the LED is showing, in a form a debugger can read.
 */
typedef enum
{
    /** Eth_Init() or Eth_Start() failed. Red, fast. */
    APP_STATUS_INIT_FAILED = 0,
    /** Stack up, loopback self test failed. Red, slow. */
    APP_STATUS_SELFTEST_FAILED,
    /** Running, link down. Blue, slow. */
    APP_STATUS_LINK_DOWN,
    /** Running, link up. Green, slow. */
    APP_STATUS_LINK_UP
} App_StatusType;

/**
 * \brief Everything worth knowing about this run, in one place.
 *
 * \details
 * Deliberately flat and made only of types a debugger renders without help.
 * The enumerated members show as names rather than numbers, which is why
 * \ref Eth_ReturnType is stored instead of an integer code.
 */
typedef struct
{
    /** #APP_DIAG_MAGIC once main() has started. */
    uint32_t magic;
    /** Main loop passes completed. Frozen means the loop has stopped. */
    uint32_t pass;
    /** The indication currently on the LED. */
    App_StatusType status;
    /** Result of Eth_Init(). */
    Eth_ReturnType initResult;
    /** Result of Eth_Start(), or ETH_E_STATE if it was never attempted. */
    Eth_ReturnType startResult;
    /** Result of Eth_SelfTestLoopback(), or ETH_E_STATE if not attempted. */
    Eth_ReturnType selfTestResult;

    /** Verdict from Eth_SelfTestPhyLoopback(); ETH_E_STATE if not attempted. */
    Eth_ReturnType phyLoopbackResult;
    /** Most recent non-OK result from Eth_MainFunction(); ETH_OK if none. */
    Eth_ReturnType lastPollResult;
    /** Result of the direct MDIO read of the PHY identity registers. */
    Eth_ReturnType phyIdResult;
    /** PHY identifier 1. 0x0022 for a genuine KSZ8091. */
    uint16_t phyId1;
    /** PHY identifier 2. 0x156x; the low nibble is the silicon revision. */
    uint16_t phyId2;
    /** Link state as of the last loop pass. */
    Eth_LinkStateType link;
    /** MAC driver counters as of the last loop pass. */
    Eth_MacStatsType stats;
    /** Protocol-layer counters as of the last loop pass. Every silent
     *  discard in ARP, IPv4, ICMP and UDP lands here and nowhere else. */
    Eth_Net_StatsType netStats;
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    /**
     * Verdict from Eth_SelfTestRxInterrupt(); ETH_E_STATE if not attempted.
     *
     * The one field that speaks to interrupt delivery. The two loopback
     * results either side of it poll the descriptor ring and would read
     * ETH_OK with the vector unrouted and the controller masked.
     */
    Eth_ReturnType rxIrqSelfTestResult;
    /**
     * Millisecond time base as of the last loop pass.
     *
     * Frozen while `pass` advances means SysTick is not firing, and every
     * interval in the stack - the link poll above all - has stopped with it.
     * Advancing while `pass` is frozen means the loop is stuck somewhere
     * that is not the sleep.
     */
    uint32_t timeMs;
    /**
     * Passes on which Eth_MainFunction() found no receive event.
     *
     * Expected to be the large majority: the tick wakes the loop a thousand
     * times a second and traffic does not. Its use is as a denominator - if
     * this and `pass` advance together while stats.rxIrqCount stays at zero,
     * nothing is arriving at the handler.
     */
    uint32_t idleWakeups;
#endif
#if (ETH_CFG_ENABLE_UDP != 0)
    /** Result of binding the echo service; ETH_E_STATE if not attempted. */
    Eth_ReturnType udpBindResult;
    /** Datagrams delivered to the echo callback. */
    uint32_t udpRxCount;
    /** Payload octets delivered, so a zero-length datagram is still visible
     *  as a count without bytes. */
    uint32_t udpRxBytes;
    /** Echo replies that Eth_Udp_Send() accepted. */
    uint32_t udpTxOk;
    /** Echo replies it refused. Non-zero with udpRxCount climbing means the
     *  receive half works and the transmit half does not - which is a much
     *  narrower fault than "UDP is broken". */
    uint32_t udpTxFail;
    /** The first non-OK result Eth_Udp_Send() returned, kept rather than
     *  counted: the first distinct failure identifies the fault. */
    Eth_ReturnType udpLastTxError;
    /** Largest payload echoed. Should reach 1472 under the MTU-edge test. */
    uint16_t udpMaxLen;
    /** Smallest payload echoed. Reads 0 after a zero-length datagram, which
     *  is a legal UDP payload and a common thing to get wrong. */
    uint16_t udpMinLen;
#if (ETH_CFG_UDP_SELFTEST != 0)
    /** Verdict of Eth_Udp_SelfTest(); ETH_E_STATE if it was not attempted. */
    Eth_ReturnType udpSelfTestResult;
    /** Number of the first self-test case that failed, 0 when all passed.
     *  This is the field to read: the verdict says something broke, this
     *  says which property, and the case numbers are documented in
     *  Eth_Udp.c beside the case that carries each one. */
    uint32_t udpSelfTestCase;
#endif
#endif
#if (ETH_CFG_ENABLE_TCP != 0)
    /** Result of Eth_Tcp_Listen(); ETH_E_STATE if not attempted. */
    Eth_ReturnType tcpListenResult;
    /** Octets the echo service read from peers. */
    uint32_t tcpRxBytes;
    /** Octets it queued back. */
    uint32_t tcpTxBytes;
    /** Times Eth_Tcp_Send() took fewer octets than offered: the send ring
     *  was full and the remainder waited for ETH_TCP_EVENT_SENT. Normal
     *  under bulk traffic; a count of how often the peer out-ran us. */
    uint32_t tcpSendShort;
    /** Lifecycle events, indexed by Eth_Tcp_EventType. */
    uint32_t tcpEvents[8];
    /** Module counters as of the last loop pass. */
    Eth_Tcp_StatsType tcpStats;
    /** Live view of connection 0 as of the last loop pass. */
    Eth_Tcp_ConnInfoType tcpConn0;
    /** The client connection opened on a UDP command, or CONN_NONE. */
    Eth_Tcp_ConnType tcpClient;
    /** Result of the last Eth_Tcp_Connect() attempt. */
    Eth_ReturnType tcpConnectResult;
    /** Octets received on the client connection. */
    uint32_t tcpClientRx;
#if (ETH_CFG_TCP_SELFTEST != 0)
    /** Verdict of Eth_Tcp_SelfTest(); ETH_E_STATE if not attempted. */
    Eth_ReturnType tcpSelfTestResult;
    /** First failing case, or 0. Numbered as in doc/tcp-design.html. */
    uint32_t tcpSelfTestCase;
#endif
    /** Result of App_Http_Init(); ETH_E_STATE if not attempted. */
    Eth_ReturnType httpListenResult;
    App_Http_StatsType http;
#endif
#if (ETH_CFG_ENABLE_DHCP != 0)
    /** Result of Eth_Dhcp_SelfTest(); ETH_E_STATE if not attempted. */
    Eth_ReturnType dhcpSelfTestResult;
    uint32_t dhcpSelfTestCase;
    /** The DHCP client, as of the last snapshot. */
    Eth_Dhcp_InfoType dhcp;
#endif
} App_DiagType;

/**
 * \brief The diagnostic block. Read this in the debugger.
 *
 * \details
 * Volatile so the compiler cannot decide the writes are dead - nothing in
 * the program ever reads most of these fields, which is exactly what
 * optimisation removes.
 *
 * MISRA deviation: Rule 8.7 (objects used in only one translation unit
 * should have internal linkage). External linkage is the entire purpose of
 * this object: it guarantees a global symbol in the ELF and the map file
 * that any debugger resolves by name, which is the one channel that still
 * works when there is no console and no LED.
 */
volatile App_DiagType App_Diag;

#if (ETH_CFG_ENABLE_UDP != 0)

/**
 * \brief Port the echo service listens on.
 *
 * \details
 * 7 is the echo protocol of RFC 862. Chosen because every host tool already
 * knows what it is for, so a test needs no agreement about port numbers -
 * and because a service that returns exactly what it was sent makes the
 * host's own comparison the oracle, rather than anything running on the
 * board.
 */
#define APP_UDP_ECHO_PORT       (7U)

/**
 * \brief Echo a datagram back to whoever sent it.
 *
 * \param[in] srcIp   Sender's address.
 * \param[in] srcPort Sender's port.
 * \param[in] dstPort Ignored; only one port is bound.
 * \param[in] payload Borrowed, and dead the moment this returns.
 * \param[in] length  Payload octets. Zero is legal and is echoed as zero.
 *
 * \details
 * The reply is sent from inside the callback, which is exactly the case the
 * interface documents as safe: this runs in thread context inside the
 * receive drain, and the sender's hardware address was learned from the
 * frame that just arrived, so ARP cannot miss.
 *
 * \note The payload is passed straight back to Eth_Udp_Send() without being
 *       copied. That is sound only because Eth_Udp_Send() finishes with the
 *       data before it returns - it copies into the transmit buffer. It
 *       would NOT be sound to store the pointer, and the difference is the
 *       whole reason \ref eth_udp_borrow exists.
 *
 * \note A sender using source port 0 is telling us it wants no reply. The
 *       reply is skipped rather than sent to port 0, which is unaddressable
 *       and would be refused by Eth_Udp_Send() anyway - skipping it keeps
 *       udpTxFail meaningful.
 */
static void App_UdpEcho(Eth_Ipv4AddrType srcIp,
                        uint16_t         srcPort,
                        uint16_t         dstPort,
                        const uint8_t   *payload,
                        uint16_t         length)
{
    Eth_ReturnType ret;

    (void)dstPort;

    App_Diag.udpRxCount++;
    App_Diag.udpRxBytes += (uint32_t)length;

    if (length > App_Diag.udpMaxLen)
    {
        App_Diag.udpMaxLen = length;
    }

    if ((App_Diag.udpRxCount == 1UL) || (length < App_Diag.udpMinLen))
    {
        App_Diag.udpMinLen = length;
    }

    if (srcPort == 0U)
    {
        /* No reply wanted. Not an error, so nothing is counted as one. */
    }
    else
    {
        ret = Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_UDP_ECHO_PORT,
                           payload, length);

        if (ret == ETH_OK)
        {
            App_Diag.udpTxOk++;
        }
        else
        {
            App_Diag.udpTxFail++;

            if (App_Diag.udpLastTxError == ETH_OK)
            {
                App_Diag.udpLastTxError = ret;
            }
        }
    }
}

#endif /* ETH_CFG_ENABLE_UDP */

#if (ETH_CFG_ENABLE_TCP != 0)

/** \brief Port the TCP echo service listens on. RFC 862, as for UDP. */
#define APP_TCP_ECHO_PORT       (7U)

/** \brief UDP port for test control: loss injection and client opens. */
#define APP_CONTROL_PORT        (9U)

/** \brief Port the HTTP status page listens on. */
#define APP_HTTP_PORT           (80U)

/** \brief Scratch for moving octets from a receive ring to a send ring. */
static uint8_t App_TcpScratch[512];

/** \brief Pending echo octets that did not fit the send ring. */
static uint16_t App_TcpPending[ETH_CFG_TCP_MAX_CONNS];

/**
 * \brief Move as much as possible from the receive ring to the send ring.
 *
 * \param[in] conn The connection.
 *
 * \details
 * The pull API's echo loop: read what the peer sent, queue it back, and
 * stop when the send ring is full - ETH_TCP_EVENT_SENT will call this
 * again. Reading in bounded pieces keeps the scratch buffer small and
 * hands the receive ring back to the window quickly.
 *
 * What is read but could not be queued is a real loss for an echo
 * service, so nothing is read that cannot be queued: the read size is
 * capped by the send ring's free space first.
 */
static void App_TcpEchoPump(Eth_Tcp_ConnType conn)
{
    uint16_t room;
    uint16_t got;
    uint16_t queued;
    bool     more = true;

    while (more)
    {
        room = Eth_Tcp_SendFree(conn);
        if (room > (uint16_t)sizeof(App_TcpScratch))
        {
            room = (uint16_t)sizeof(App_TcpScratch);
        }

        if ((room == 0U) || (Eth_Tcp_RecvAvailable(conn) == 0U))
        {
            more = false;
        }
        else
        {
            (void)Eth_Tcp_Recv(conn, App_TcpScratch, room, &got);
            if (got == 0U)
            {
                more = false;
            }
            else
            {
                App_Diag.tcpRxBytes += got;
                (void)Eth_Tcp_Send(conn, App_TcpScratch, got, &queued);
                App_Diag.tcpTxBytes += queued;
                if (queued < got)
                {
                    /* Cannot happen given the room check, but counted
                     * rather than assumed. */
                    App_Diag.tcpSendShort++;
                    more = false;
                }
            }
        }
    }
}

/**
 * \brief Echo service events.
 *
 * \details
 * DATA pumps; SENT pumps again (the send ring has room now); PEER_CLOSED
 * pumps whatever is left and then closes - and only then, because a close
 * before the last octets are queued would drop them.
 */
static void App_TcpEchoEvent(Eth_Tcp_ConnType conn, Eth_Tcp_EventType event)
{
    if ((uint32_t)event < 8UL)
    {
        App_Diag.tcpEvents[(uint32_t)event]++;
    }

    switch (event)
    {
        case ETH_TCP_EVENT_ACCEPTED:
            (void)Eth_Tcp_SetNoDelay(conn, true);
            break;

        case ETH_TCP_EVENT_DATA:
        case ETH_TCP_EVENT_SENT:
            App_TcpEchoPump(conn);
            break;

        case ETH_TCP_EVENT_PEER_CLOSED:
            App_TcpEchoPump(conn);
            if (Eth_Tcp_RecvAvailable(conn) == 0U)
            {
                (void)Eth_Tcp_Close(conn);
            }
            else
            {
                /* Send ring full; finish on the next SENT. */
                App_TcpPending[conn] = 1U;
            }
            break;

        case ETH_TCP_EVENT_CONNECTED:
        case ETH_TCP_EVENT_CONNECT_FAILED:
        case ETH_TCP_EVENT_CLOSED:
        case ETH_TCP_EVENT_ABORTED:
        default:
            if ((uint32_t)conn < (uint32_t)ETH_CFG_TCP_MAX_CONNS)
            {
                App_TcpPending[conn] = 0U;
            }
            break;
    }

    if ((event == ETH_TCP_EVENT_SENT) && ((uint32_t)conn < (uint32_t)ETH_CFG_TCP_MAX_CONNS) &&
        (App_TcpPending[conn] != 0U) && (Eth_Tcp_RecvAvailable(conn) == 0U))
    {
        App_TcpPending[conn] = 0U;
        (void)Eth_Tcp_Close(conn);
    }
}

/**
 * \brief Client-side events for a connection this board opened.
 *
 * \details
 * On connect, sends a greeting; echoes anything received back; closes
 * when the peer does. This is what the wire test drives from a PowerShell
 * listener to prove the active-open path.
 */
static void App_TcpClientEvent(Eth_Tcp_ConnType conn, Eth_Tcp_EventType event)
{
    static const uint8_t hello[] = { 'H', 'E', 'L', 'L', 'O', ' ', 'F', 'R', 'O', 'M', ' ',
                                     'S', '3', '2', 'K', '3', '4', '4', '\n' };
    uint16_t got;

    if ((uint32_t)event < 8UL)
    {
        App_Diag.tcpEvents[(uint32_t)event]++;
    }

    switch (event)
    {
        case ETH_TCP_EVENT_CONNECTED:
            (void)Eth_Tcp_SetNoDelay(conn, true);
            (void)Eth_Tcp_Send(conn, hello, (uint16_t)sizeof(hello), NULL);
            break;

        case ETH_TCP_EVENT_DATA:
            (void)Eth_Tcp_Recv(conn, App_TcpScratch, (uint16_t)sizeof(App_TcpScratch), &got);
            App_Diag.tcpClientRx += got;
            (void)Eth_Tcp_Send(conn, App_TcpScratch, got, NULL);
            break;

        case ETH_TCP_EVENT_PEER_CLOSED:
            (void)Eth_Tcp_Close(conn);
            break;

        case ETH_TCP_EVENT_CLOSED:
        case ETH_TCP_EVENT_ABORTED:
        case ETH_TCP_EVENT_CONNECT_FAILED:
            App_Diag.tcpClient = ETH_TCP_CONN_NONE;
            break;

        case ETH_TCP_EVENT_ACCEPTED:
        case ETH_TCP_EVENT_SENT:
        default:
            break;
    }
}

/**
 * \brief UDP control port: test commands from the host.
 *
 * \details
 * Two commands, both plain ASCII so PowerShell can send them:
 *   "drop <txModulo> <rxModulo>"   arm or disarm the loss injector
 *   "connect <port>"               open a TCP connection back to the
 *                                  sender's address on <port>
 * Anything else is ignored. The reply is "ok" or "err". A test tool, on
 * an unprivileged port, doing nothing an attacker could not already do
 * with physical access to the cable - but not a thing to leave on a
 * production build, which is why it lives under ETH_CFG_TCP_TEST_HOOKS.
 */
/**
 * Reply under construction for the control port. Sized to the largest
 * UDP payload an Ethernet frame carries, and every writer below checks
 * its space first. The first version was 512 octets with a formatter that
 * checked only the key: a "trace 14" reply is about 840 octets, and each
 * one wrote the difference into whatever the linker had placed after this
 * array. The board did not fault; it went deaf and its diagnostics turned
 * to garbage, some minutes later, which took a halted core to explain.
 */
#define APP_CTRL_REPLY_MAX      (1400U)
static uint8_t App_CtrlReply[APP_CTRL_REPLY_MAX];

/**
 * Append "key=value " to the reply. Decimal, no library: the build links
 * nosys and the reply must not pull printf into a bare-metal image.
 */
static uint16_t App_PutU32(uint16_t pos, const char *key, uint32_t value)
{
    uint8_t  digits[10];
    uint32_t n = 0UL;
    uint32_t v = value;
    bool     hasKey = (key[0] != (char)0);
    uint32_t keyLen = 0UL;

    while (key[keyLen] != (char)0)
    {
        keyLen++;
    }
    /* Key, '=', ten digits, blank, and the terminating newline the caller
     * adds: refuse the whole item rather than any part of it. */
    if (((uint32_t)pos + keyLen + 13UL) > (uint32_t)sizeof(App_CtrlReply))
    {
        return pos;
    }
    while (key[0] != (char)0)
    {
        App_CtrlReply[pos] = (uint8_t)key[0];
        pos++;
        key = &key[1];
    }
    if (hasKey)
    {
        App_CtrlReply[pos] = (uint8_t)'=';     /* A bare number has no key. */
        pos++;
    }

    do
    {
        digits[n] = (uint8_t)('0' + (v % 10UL));
        v /= 10UL;
        n++;
    } while ((v != 0UL) && (n < 10UL));

    while (n > 0UL)
    {
        n--;
        App_CtrlReply[pos] = digits[n];
        pos++;
    }
    App_CtrlReply[pos] = (uint8_t)' ';
    pos++;

    return pos;
}

/** The whole statistics block as text. */
static uint16_t App_FormatStats(void)
{
    const Eth_Tcp_StatsType *st = Eth_Tcp_GetStats();
    uint16_t pos = 0U;

    pos = App_PutU32(pos, "rx",   st->rxSegments);
    pos = App_PutU32(pos, "bsum", st->rxBadSum);
    pos = App_PutU32(pos, "bhdr", st->rxBadHeader);
    pos = App_PutU32(pos, "oow",  st->rxOutOfWindow);
    pos = App_PutU32(pos, "oooh", st->rxOooHeld);
    pos = App_PutU32(pos, "oood", st->rxOooDropped);
    pos = App_PutU32(pos, "ooom", st->rxOooMerged);
    pos = App_PutU32(pos, "trim", st->rxTrimmed);
    pos = App_PutU32(pos, "rxo",  st->rxDataOctets);
    pos = App_PutU32(pos, "full", st->rxRingFull);
    pos = App_PutU32(pos, "tx",   st->txSegments);
    pos = App_PutU32(pos, "txo",  st->txDataOctets);
    pos = App_PutU32(pos, "txf",  st->txFailed);
    pos = App_PutU32(pos, "rtx",  st->retransmits);
    pos = App_PutU32(pos, "frtx", st->fastRetransmits);
    pos = App_PutU32(pos, "bko",  st->rtoBackoffs);
    pos = App_PutU32(pos, "dupr", st->dupAcksRx);
    pos = App_PutU32(pos, "dupt", st->dupAcksTx);
    pos = App_PutU32(pos, "prb",  st->persistProbes);
    pos = App_PutU32(pos, "wup",  st->windowUpdates);
    pos = App_PutU32(pos, "synr", st->synAckResent);
    pos = App_PutU32(pos, "rsts", st->rstSent);
    pos = App_PutU32(pos, "rstr", st->rstRx);
    pos = App_PutU32(pos, "chal", st->challengeAcks);
    pos = App_PutU32(pos, "busy", st->refusedBusy);
    pos = App_PutU32(pos, "acc",  st->accepted);
    pos = App_PutU32(pos, "con",  st->connected);
    pos = App_PutU32(pos, "cf",   st->connectFailed);
    pos = App_PutU32(pos, "cc",   st->closedClean);
    pos = App_PutU32(pos, "ab",   st->aborted);
    pos = App_PutU32(pos, "tw",   st->timeWaitExpired);
    pos = App_PutU32(pos, "ld",   st->linkDrops);
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
    pos = App_PutU32(pos, "dtx",  st->testDroppedTx);
    pos = App_PutU32(pos, "drx",  st->testDroppedRx);
#endif
    pos = App_PutU32(pos, "erx",  App_Diag.tcpRxBytes);
    pos = App_PutU32(pos, "etx",  App_Diag.tcpTxBytes);
    {
        /* The MAC's view: frames the receive ring could not hold, and
         * receive and transmit errors. A TCP gap with no injected loss
         * points here. */
        const Eth_MacStatsType *mac = Eth_Mac_GetStats();
        pos = App_PutU32(pos, "mrxd", mac->rxDropped);
        pos = App_PutU32(pos, "mrxe", mac->rxErrors);
        pos = App_PutU32(pos, "mtxe", mac->txErrors);
        pos = App_PutU32(pos, "mrx",  mac->rxFrames);
        pos = App_PutU32(pos, "mtx",  mac->txFrames);
    }
    App_CtrlReply[pos] = (uint8_t)10U;
    pos++;

    return pos;
}

#if (ETH_CFG_TCP_TEST_HOOKS != 0)
/** Append one character. */
static uint16_t App_PutCh(uint16_t pos, char ch)
{
    if (pos < (uint16_t)(sizeof(App_CtrlReply) - 2U))
    {
        App_CtrlReply[pos] = (uint8_t)ch;
        pos++;
    }
    return pos;
}

/**
 * The newest entries of the segment trace, oldest first, one per line:
 * "R|T time FLAGS seq ack wnd len port state".
 */
static uint16_t App_FormatTrace(uint32_t count)
{
    Eth_Tcp_TraceType e;
    uint16_t pos = 0U;
    uint32_t back;

    if (count > ((uint32_t)sizeof(App_CtrlReply) / 64UL))
    {
        count = (uint32_t)sizeof(App_CtrlReply) / 64UL;   /* One line is under 64 octets. */
    }
    for (back = count; back > 0UL; back--)
    {
        if (Eth_Tcp_TestGetTrace(back - 1UL, &e))
        {
            pos = App_PutCh(pos, (e.tx != 0U) ? 'T' : 'R');
            pos = App_PutU32(pos, "", e.timeMs);
            pos = App_PutCh(pos, ((e.flags & ETH_TCP_FLAG_SYN) != 0U) ? 'S' : '.');
            pos = App_PutCh(pos, ((e.flags & ETH_TCP_FLAG_ACK) != 0U) ? 'A' : '.');
            pos = App_PutCh(pos, ((e.flags & ETH_TCP_FLAG_FIN) != 0U) ? 'F' : '.');
            pos = App_PutCh(pos, ((e.flags & ETH_TCP_FLAG_RST) != 0U) ? 'R' : '.');
            pos = App_PutCh(pos, ((e.flags & ETH_TCP_FLAG_PSH) != 0U) ? 'P' : '.');
            pos = App_PutCh(pos, ' ');
            pos = App_PutU32(pos, "", e.seq);
            pos = App_PutU32(pos, "", e.ack);
            pos = App_PutU32(pos, "", e.wnd);
            pos = App_PutU32(pos, "", e.len);
            pos = App_PutU32(pos, "", e.port);
            pos = App_PutU32(pos, "", e.state);
            pos = App_PutCh(pos, (char)10);
        }
    }
    if (pos == 0U)
    {
        pos = App_PutCh(pos, (char)10);
    }
    return pos;
}
#endif

/** Append "key=a.b.c.d ". */
static uint16_t App_PutIp(uint16_t pos, const char *key, Eth_Ipv4AddrType ip)
{
    pos = App_PutU32(pos, key, (ip >> 24) & 0xFFUL);
    if (pos > 0U) { pos--; }                       /* Replace the blank... */
    App_CtrlReply[pos] = (uint8_t)'.'; pos++;      /* ...with a dot.       */
    pos = App_PutU32(pos, "", (ip >> 16) & 0xFFUL); pos--; App_CtrlReply[pos] = (uint8_t)'.'; pos++;
    pos = App_PutU32(pos, "", (ip >> 8) & 0xFFUL);  pos--; App_CtrlReply[pos] = (uint8_t)'.'; pos++;
    pos = App_PutU32(pos, "", ip & 0xFFUL);
    return pos;
}

/** Parse "a.b.c.d" at payload[i]; advances i. Returns false if malformed. */
static bool App_ParseIp(const uint8_t *payload, uint16_t length, uint16_t *i, Eth_Ipv4AddrType *ip)
{
    uint32_t octet;
    uint32_t value = 0UL;
    uint32_t k;
    uint16_t j = *i;
    bool     ok = true;

    for (k = 0UL; (k < 4UL) && ok; k++)
    {
        octet = 0UL;
        if ((j >= length) || (payload[j] < '0') || (payload[j] > '9'))
        {
            ok = false;
        }
        while ((j < length) && (payload[j] >= '0') && (payload[j] <= '9'))
        {
            octet = (octet * 10UL) + (uint32_t)(payload[j] - '0');
            j++;
        }
        if (octet > 255UL) { ok = false; }
        value = (value << 8) | octet;
        if ((k < 3UL) && ok)
        {
            if ((j < length) && (payload[j] == '.')) { j++; } else { ok = false; }
        }
    }
    *i  = j;
    *ip = value;
    return ok;
}

#if (ETH_CFG_ENABLE_DHCP != 0)
/** The station's addresses and the DHCP client, as text. */
static uint16_t App_FormatIp(void)
{
    Eth_Dhcp_InfoType d;
    uint16_t pos = 0U;

    Eth_Dhcp_GetInfo(&d);
    pos = App_PutIp(pos, "ip",   Eth_Net_GetIpAddress());
    pos = App_PutIp(pos, "mask", Eth_Net_GetNetmask());
    pos = App_PutIp(pos, "gw",   Eth_Net_GetGateway());
    pos = App_PutU32(pos, "dhcp", (uint32_t)d.state);
    pos = App_PutU32(pos, "fb",   d.fallbackActive ? 1UL : 0UL);
    pos = App_PutIp(pos, "server", d.server);
    pos = App_PutU32(pos, "lease", d.leaseS);
    pos = App_PutU32(pos, "left",  d.leaseLeftS);
    pos = App_PutU32(pos, "t1",    d.t1S);
    pos = App_PutU32(pos, "disc",  d.discoverSent);
    pos = App_PutU32(pos, "req",   d.requestSent);
    pos = App_PutU32(pos, "offer", d.offersRx);
    pos = App_PutU32(pos, "ack",   d.acksRx);
    pos = App_PutU32(pos, "nak",   d.naksRx);
    pos = App_PutU32(pos, "ign",   d.ignoredRx);
    App_CtrlReply[pos] = (uint8_t)10U;
    pos++;
    return pos;
}
#endif

/** One connection's control block as text. */
static uint16_t App_FormatInfo(Eth_Tcp_ConnType conn)
{
    Eth_Tcp_ConnInfoType info;
    uint16_t pos = 0U;

    if (Eth_Tcp_GetInfo(conn, &info) != ETH_OK)
    {
        pos = App_PutU32(pos, "st", 0UL);
    }
    else
    {
        pos = App_PutU32(pos, "st",   (uint32_t)info.state);
        pos = App_PutU32(pos, "rport", info.remotePort);
        pos = App_PutU32(pos, "una",  info.sndUna);
        pos = App_PutU32(pos, "nxt",  info.sndNxt);
        pos = App_PutU32(pos, "wnd",  info.sndWnd);
        pos = App_PutU32(pos, "cwnd", info.cwnd);
        pos = App_PutU32(pos, "ssth", info.ssthresh);
        pos = App_PutU32(pos, "rnxt", info.rcvNxt);
        pos = App_PutU32(pos, "rwnd", info.rcvWnd);
        pos = App_PutU32(pos, "srtt", info.srttMs);
        pos = App_PutU32(pos, "rttv", info.rttvarMs);
        pos = App_PutU32(pos, "rto",  info.rtoMs);
        pos = App_PutU32(pos, "mss",  info.sndMss);
        pos = App_PutU32(pos, "sq",   info.sndQueued);
        pos = App_PutU32(pos, "rq",   info.rcvQueued);
        pos = App_PutU32(pos, "ret",  info.retries);
        pos = App_PutU32(pos, "nagle", info.nagle ? 1UL : 0UL);
    }
    App_CtrlReply[pos] = (uint8_t)10U;
    pos++;

    return pos;
}

static void App_Control(Eth_Ipv4AddrType srcIp, uint16_t srcPort, uint16_t dstPort,
                        const uint8_t *payload, uint16_t length)
{
    static const uint8_t okMsg[]  = { 'o', 'k', '\n' };
    static const uint8_t errMsg[] = { 'e', 'r', 'r', '\n' };
    uint32_t a = 0UL;
    uint32_t b = 0UL;
    uint16_t i;
    bool     ok = false;
    Eth_Tcp_ConnType conn;

    (void)dstPort;

    /* A tiny parser: a word, then up to two decimal numbers. */
    if ((length >= 5U) && (payload[0] == 'd') && (payload[1] == 'r') && (payload[2] == 'o') && (payload[3] == 'p'))
    {
        i = 4U;
        while ((i < length) && (payload[i] == ' ')) { i++; }
        while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
        while ((i < length) && (payload[i] == ' ')) { i++; }
        while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { b = (b * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
        Eth_Tcp_TestSetDrop((uint16_t)a, (uint16_t)b);
        ok = true;
#endif
    }
    else if ((length >= 8U) && (payload[0] == 'c') && (payload[1] == 'o') && (payload[2] == 'n') && (payload[3] == 'n'))
    {
        i = 7U;
        while ((i < length) && (payload[i] == ' ')) { i++; }
        while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
        if ((a > 0UL) && (a < 65536UL))
        {
            App_Diag.tcpConnectResult = Eth_Tcp_Connect(srcIp, (uint16_t)a, &App_TcpClientEvent, &conn);
            if (App_Diag.tcpConnectResult == ETH_OK)
            {
                App_Diag.tcpClient = conn;
                ok = true;
            }
        }
    }
    else if ((length >= 5U) && (payload[0] == 's') && (payload[1] == 't') && (payload[2] == 'a') && (payload[3] == 't'))
    {
        /* "stats": the counters, so a test can read them mid-run. */
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, App_FormatStats());
        return;
    }
    else if ((length >= 4U) && (payload[0] == 'i') && (payload[1] == 'n') && (payload[2] == 'f') && (payload[3] == 'o'))
    {
        /* "info <n>": one connection's control block. */
        i = 4U;
        while ((i < length) && (payload[i] == ' ')) { i++; }
        while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, App_FormatInfo((Eth_Tcp_ConnType)a));
        return;
    }
#if (ETH_CFG_TCP_TEST_HOOKS != 0)
    else if ((length >= 5U) && (payload[0] == 't') && (payload[1] == 'r') && (payload[2] == 'a') && (payload[3] == 'c'))
    {
        /* "trace <n>": the last n segments seen, oldest first. */
        i = 5U;
        while ((i < length) && (payload[i] == ' ')) { i++; }
        while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, App_FormatTrace((a == 0UL) ? 14UL : a));
        return;
    }
#endif
#if (ETH_CFG_ENABLE_DHCP != 0)
    else if ((length >= 2U) && (payload[0] == 'i') && (payload[1] == 'p'))
    {
        /* "ip": addresses and the DHCP client's state. */
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, App_FormatIp());
        return;
    }
#endif
    else if ((length >= 4U) && (payload[0] == 'g') && (payload[1] == 'w') && (payload[2] == ' '))
    {
        /* "gw a.b.c.d": set the default gateway (0.0.0.0 clears it). */
        Eth_Ipv4AddrType gw = 0UL;
        i = 3U;
        if (App_ParseIp(payload, length, &i, &gw))
        {
            ok = (Eth_Net_SetAddress(Eth_Net_GetIpAddress(), Eth_Net_GetNetmask(), gw) == ETH_OK);
        }
    }
    else if ((length >= 7U) && (payload[0] == 'r') && (payload[1] == 'o') && (payload[2] == 'u') && (payload[3] == 't'))
    {
        /* "route a.b.c.d": where a datagram for that address would go. */
        Eth_Ipv4AddrType dst = 0UL;
        Eth_Ipv4AddrType hop = 0UL;
        uint16_t pos = 0U;
        i = 6U;
        if (App_ParseIp(payload, length, &i, &dst))
        {
            Eth_ReturnType r = Eth_Ipv4_NextHop(dst, &hop);
            pos = App_PutU32(pos, "ret", (uint32_t)r);
            if (r == ETH_OK) { pos = App_PutIp(pos, "hop", hop); }
        }
        else
        {
            pos = App_PutU32(pos, "ret", (uint32_t)ETH_E_PARAM);
        }
        App_CtrlReply[pos] = (uint8_t)10U; pos++;
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, pos);
        return;
    }
    else if ((length >= 9U) && (payload[0] == 'u') && (payload[1] == 'd') && (payload[2] == 'p') && (payload[3] == 's'))
    {
        /* "udpsend a.b.c.d port": one datagram there, from this port. The
         * reply names the send's return code, so a test can tell "went
         * out", "ARP pending, try again" and "no route" apart. */
        static const uint8_t hello[] = { 'h','e','l','l','o',' ','f','r','o','m',' ','s','3','2','k','3','4','4','\n' };
        Eth_Ipv4AddrType dst = 0UL;
        uint16_t pos = 0U;
        Eth_ReturnType r = ETH_E_PARAM;
        uint32_t sent = 0UL;
        i = 8U;
        if (App_ParseIp(payload, length, &i, &dst))
        {
            while ((i < length) && (payload[i] == ' ')) { i++; }
            while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
            while ((i < length) && (payload[i] == ' ')) { i++; }
            while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { b = (b * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
            if (b == 0UL) { b = 1UL; }
            if (b > 50UL) { b = 50UL; }
            if ((a > 0UL) && (a < 65536UL))
            {
                /* "udpsend ip port [count]": count datagrams, so that a test
                 * reading a frame counter has a signal well above the ARP
                 * and control traffic around it. Stops at the first error. */
                do
                {
                    r = Eth_Udp_Send(dst, (uint16_t)a, (uint16_t)APP_CONTROL_PORT, hello, (uint16_t)sizeof(hello));
                    if (r == ETH_OK) { sent++; }
                } while ((r == ETH_OK) && (sent < b));
            }
        }
        pos = App_PutU32(pos, "ret", (uint32_t)r);
        pos = App_PutU32(pos, "sent", sent);
        App_CtrlReply[pos] = (uint8_t)10U; pos++;
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, pos);
        return;
    }
    else if ((length >= 5U) && (payload[0] == 'd') && (payload[1] == 'n') && (payload[2] == 's') && (payload[3] == ' '))
    {
        /* "dns name": ask the lease's name server for an A record. */
        static char name[64];
        uint16_t k = 0U;
        i = 4U;
        while ((i < length) && (payload[i] != ' ') && (payload[i] != (uint8_t)10) && (payload[i] != (uint8_t)13) && (k < 63U))
        {
            name[k] = (char)payload[i]; k++; i++;
        }
        name[k] = (char)0;
        ok = (App_Client_Dns(0UL, name) == ETH_OK);
    }
    else if ((length >= 8U) && (payload[0] == 't') && (payload[1] == 'c') && (payload[2] == 'p') && (payload[3] == 'g'))
    {
        /* "tcpget a.b.c.d port [host]": GET / from that address, by way of
         * the gateway if it is off the subnet. */
        static char host[64];
        Eth_Ipv4AddrType dst = 0UL;
        uint16_t k = 0U;
        i = 7U;
        host[0] = (char)0;
        if (App_ParseIp(payload, length, &i, &dst))
        {
            while ((i < length) && (payload[i] == ' ')) { i++; }
            while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
            while ((i < length) && (payload[i] == ' ')) { i++; }
            while ((i < length) && (payload[i] != ' ') && (payload[i] != (uint8_t)10) && (payload[i] != (uint8_t)13) && (k < 63U))
            {
                host[k] = (char)payload[i]; k++; i++;
            }
            host[k] = (char)0;
            if ((a > 0UL) && (a < 65536UL))
            {
                ok = (App_Client_HttpGet(dst, (uint16_t)a, (host[0] != (char)0) ? host : NULL) == ETH_OK);
            }
        }
    }
    else if ((length >= 6U) && (payload[0] == 's') && (payload[1] == 'n') && (payload[2] == 't') && (payload[3] == 'p'))
    {
        /* "sntp a.b.c.d": one time request. */
        Eth_Ipv4AddrType dst = 0UL;
        i = 5U;
        if (App_ParseIp(payload, length, &i, &dst))
        {
            ok = (App_Client_Sntp(dst) == ETH_OK);
        }
    }
    else if ((length >= 7U) && (payload[0] == 'c') && (payload[1] == 'l') && (payload[2] == 'i') && (payload[3] == 'e'))
    {
        /* "clients": the three results on one line. */
        const App_Client_StateType *cs = App_Client_GetState();
        uint16_t pos = 0U;
        uint32_t k;
        pos = App_PutU32(pos, "dnsret", (uint32_t)cs->dnsResult);
        pos = App_PutU32(pos, "dnsdone", cs->dnsDone ? 1UL : 0UL);
        pos = App_PutU32(pos, "rcode", cs->dnsRcode);
        pos = App_PutIp(pos, "dnsip", cs->dnsAddress);
        pos = App_PutU32(pos, "httpret", (uint32_t)cs->httpResult);
        pos = App_PutU32(pos, "connected", cs->httpConnected ? 1UL : 0UL);
        pos = App_PutU32(pos, "httpdone", cs->httpDone ? 1UL : 0UL);
        pos = App_PutU32(pos, "httpbytes", cs->httpBytes);
        pos = App_PutU32(pos, "sntpret", (uint32_t)cs->sntpResult);
        pos = App_PutU32(pos, "sntpdone", cs->sntpDone ? 1UL : 0UL);
        pos = App_PutU32(pos, "unix", cs->sntpUnixSeconds);
        pos = App_PutU32(pos, "rtt", cs->sntpRoundTripMs);
        pos = App_PutU32(pos, "head", 0UL);
        for (k = 0UL; (cs->httpHead[k] != 0U) && (pos < (uint16_t)(sizeof(App_CtrlReply) - 2U)); k++)
        {
            App_CtrlReply[pos] = cs->httpHead[k]; pos++;
        }
        App_CtrlReply[pos] = (uint8_t)10U; pos++;
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, App_CtrlReply, pos);
        return;
    }
    else if ((length >= 5U) && (payload[0] == 'c') && (payload[1] == 'l') && (payload[2] == 'o') && (payload[3] == 's'))
    {
        /* "close <n>": the board closes first - the active close path. */
        i = 5U;
        while ((i < length) && (payload[i] == ' ')) { i++; }
        while ((i < length) && (payload[i] >= '0') && (payload[i] <= '9')) { a = (a * 10UL) + (uint32_t)(payload[i] - '0'); i++; }
        ok = (Eth_Tcp_Close((Eth_Tcp_ConnType)a) == ETH_OK);
    }
    else
    {
        /* Unknown. */
    }

    if (ok)
    {
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, okMsg, (uint16_t)sizeof(okMsg));
    }
    else
    {
        (void)Eth_Udp_Send(srcIp, srcPort, (uint16_t)APP_CONTROL_PORT, errMsg, (uint16_t)sizeof(errMsg));
    }
}

#endif /* ETH_CFG_ENABLE_TCP */

/* ---------------------------------------------------------------------- */
/* Internal helpers                                                        */
/* ---------------------------------------------------------------------- */

static void App_SwtDisable(void);
static void App_LedPadInit(uint32_t pad);
static void App_LedInit(void);
static void App_LedSet(uint32_t pad, bool on);
static void App_LedUpdate(App_StatusType status, uint32_t ticks);
static void App_ReadPhyId(void);
static void App_Snapshot(void);
static App_StatusType App_Classify(void);

/**
 * \brief Stop the software watchdog.
 *
 * \details
 * The S32K3 software watchdog can be enabled out of reset. If it is, and
 * nothing services it, the part resets every few hundred milliseconds. With
 * no console the symptom is a board that "sometimes blinks oddly" or "never
 * starts", and every Ethernet fault theory gets tested against a target that
 * is silently restarting underneath. Disabling it up front removes that
 * whole class of confusion; a production build would service it instead.
 *
 * The control registers are locked after reset, and the unlock is a fixed
 * two-word sequence written to the service register in that order.
 */
static void App_SwtDisable(void)
{
    IP_SWT_0->SR = APP_SWT_UNLOCK_WORD_1;
    IP_SWT_0->SR = APP_SWT_UNLOCK_WORD_2;
    IP_SWT_0->CR &= ~SWT_CR_WEN_MASK;
}

/**
 * \brief Configure one LED pad as a GPIO output.
 *
 * \param[in] pad Pad number.
 *
 * \details
 * SSS = 0 selects GPIO and OBE enables the output buffer. Nothing else is
 * needed: these pads drive a transistor base through 10K, so drive strength
 * and slew rate are irrelevant here, unlike on the RMII pins.
 */
static void App_LedPadInit(uint32_t pad)
{
    IP_SIUL2->MSCR[pad] = SIUL2_MSCR_OBE_MASK;
}

/**
 * \brief Configure all three LED channels and switch them off.
 *
 * \details
 * Explicitly driving all three low first means a lit LED later is always
 * something this program did, never a reset default left over - which
 * matters when the first thing to check is whether the code is running at
 * all.
 */
static void App_LedInit(void)
{
    App_LedPadInit(APP_LED_RED_PAD);
    App_LedPadInit(APP_LED_GREEN_PAD);
    App_LedPadInit(APP_LED_BLUE_PAD);

    App_LedSet(APP_LED_RED_PAD,   false);
    App_LedSet(APP_LED_GREEN_PAD, false);
    App_LedSet(APP_LED_BLUE_PAD,  false);
}

/**
 * \brief Drive one LED channel.
 *
 * \param[in] pad Pad number.
 * \param[in] on  true lights the LED.
 *
 * \note Active HIGH - see the transistor discussion in the file header.
 */
static void App_LedSet(uint32_t pad, bool on)
{
    if (on)
    {
        APP_GPDO(pad) = 1U;
    }
    else
    {
        APP_GPDO(pad) = 0U;
    }
}

/**
 * \brief Show one status on the LED.
 *
 * \param[in] status What to indicate.
 * \param[in] ticks  Main loop passes so far; the blink phase is derived from
 *                   it, so no timer is needed.
 *
 * \details
 * All three channels are written on every call, not just the active one. A
 * status change would otherwise leave the previous colour lit alongside the
 * new one, and two colours at once on a common package reads as a third
 * colour - a green-plus-red "amber" that means nothing and is easy to
 * misread as a state the program does not have.
 *
 * The blink is derived from a pass counter rather than wall-clock time, so
 * it is only as accurate as #APP_TICK_US plus however long a pass takes.
 * That is fine: nobody times a status LED, they only have to tell 5 Hz from
 * 1 Hz.
 */
static void App_LedUpdate(App_StatusType status, uint32_t ticks)
{
    uint32_t halfPeriod;
    bool     phaseOn;
    bool     red   = false;
    bool     green = false;
    bool     blue  = false;

    if (status == APP_STATUS_INIT_FAILED)
    {
        halfPeriod = APP_BLINK_FAST_HALF_TICKS;
    }
    else
    {
        halfPeriod = APP_BLINK_SLOW_HALF_TICKS;
    }

    phaseOn = (((ticks / halfPeriod) & 1UL) == 0UL);

    switch (status)
    {
        case APP_STATUS_INIT_FAILED:
        case APP_STATUS_SELFTEST_FAILED:
            red = phaseOn;
            break;

        case APP_STATUS_LINK_DOWN:
            blue = phaseOn;
            break;

        case APP_STATUS_LINK_UP:
            green = phaseOn;
            break;

        default:
            /* Unreachable, but an unexpected value must not leave the LED
             * showing a status that was never computed. */
            break;
    }

    App_LedSet(APP_LED_RED_PAD,   red);
    App_LedSet(APP_LED_GREEN_PAD, green);
    App_LedSet(APP_LED_BLUE_PAD,  blue);
}

/**
 * \brief Read the PHY identity registers straight over MDIO.
 *
 * \details
 * The PHY driver already checks these during its probe, so this is
 * redundant - deliberately. Recording the raw values costs two MDIO reads
 * once, and turns "probe failed" into a specific diagnosis without a second
 * debug session: 0xFFFF on both means MDIO is floating (no pull-up, wrong
 * IMCR, wrong pad), 0x0000 means the PHY is still held in reset or has no
 * clock, and a plausible-but-wrong identifier means the board is populated
 * with a different transceiver than this build expects.
 *
 * The low nibble of identifier 2 is the silicon revision and varies between
 * parts, so it is stored raw here rather than masked; the driver is the
 * layer that masks it before comparing.
 */
static void App_ReadPhyId(void)
{
    uint16_t       id1 = 0U;
    uint16_t       id2 = 0U;
    Eth_ReturnType result;

    result = Eth_Mac_MdioRead((uint8_t)ETH_PHY_ADDR, KSZ_REG_PHYID1, &id1);
    if (result == ETH_OK)
    {
        result = Eth_Mac_MdioRead((uint8_t)ETH_PHY_ADDR, KSZ_REG_PHYID2, &id2);
    }

    App_Diag.phyIdResult = result;
    App_Diag.phyId1      = id1;
    App_Diag.phyId2      = id2;
}

/**
 * \brief Copy the live link state and MAC counters into \ref App_Diag.
 *
 * \details
 * Done on every pass rather than occasionally, so that halting the core at
 * an arbitrary moment shows the present state instead of something up to a
 * refresh interval old. The cost is a dozen word writes against a
 * #APP_TICK_US busy-wait, which is not measurable.
 *
 * Members are copied one at a time rather than by structure assignment
 * because the destination is volatile, and a whole-structure copy into
 * volatile storage is exactly the construct compilers treat inconsistently.
 */
static void App_Snapshot(void)
{
    const Eth_MacStatsType *stats;
    Eth_LinkStateType       link;

    if (Eth_GetLinkState(&link) == ETH_OK)
    {
        App_Diag.link.up     = link.up;
        App_Diag.link.speed  = link.speed;
        App_Diag.link.duplex = link.duplex;
    }

    stats = Eth_Mac_GetStats();
    App_Diag.netStats = *Eth_Net_GetStats();
    App_Diag.stats.txFrames   = stats->txFrames;
    App_Diag.stats.rxFrames   = stats->rxFrames;
    App_Diag.stats.txErrors   = stats->txErrors;
    App_Diag.stats.rxErrors   = stats->rxErrors;
    App_Diag.stats.rxDropped  = stats->rxDropped;
    App_Diag.stats.txTimeouts = stats->txTimeouts;
#if (ETH_CFG_ENABLE_TCP != 0)
    App_Diag.tcpStats = *Eth_Tcp_GetStats();
    {
        /* Through a local: the API takes a plain pointer, App_Diag is
         * volatile so the debugger sees every field. */
        Eth_Tcp_ConnInfoType info;
        if (Eth_Tcp_GetInfo(0U, &info) != ETH_OK)
        {
            info.state = ETH_TCP_CLOSED;
        }
        App_Diag.tcpConn0 = info;
    }
    App_Diag.http = *App_Http_GetStats();
#endif
#if (ETH_CFG_ENABLE_DHCP != 0)
    {
        Eth_Dhcp_InfoType d;
        Eth_Dhcp_GetInfo(&d);
        App_Diag.dhcp = d;
    }
#endif
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    App_Diag.stats.rxIrqCount      = stats->rxIrqCount;
    App_Diag.stats.rxIrqSpurious   = stats->rxIrqSpurious;
    App_Diag.stats.rxIrqStatusSeen = stats->rxIrqStatusSeen;
#endif
}

/**
 * \brief Decide which of the four indications applies.
 *
 * \return The status, most severe first.
 *
 * \details
 * The order is the order of dependency, so the LED always names the lowest
 * broken layer rather than a symptom of it. A board whose MAC clock is dead
 * also has no link, but reporting "link down" there would send someone to
 * look at the cable.
 */
static App_StatusType App_Classify(void)
{
    App_StatusType status;

    if ((App_Diag.initResult != ETH_OK) || (App_Diag.startResult != ETH_OK))
    {
        status = APP_STATUS_INIT_FAILED;
    }
    else if (App_Diag.selfTestResult != ETH_OK)
    {
        status = APP_STATUS_SELFTEST_FAILED;
    }
    else if (!App_Diag.link.up)
    {
        status = APP_STATUS_LINK_DOWN;
    }
    else
    {
        status = APP_STATUS_LINK_UP;
    }

    return status;
}

/* ---------------------------------------------------------------------- */
/* Entry point                                                             */
/* ---------------------------------------------------------------------- */

/**
 * \brief Bring the stack up, self test it, then poll forever.
 *
 * \details
 * The ordering is the bring-up order from doc/TEST_PLAN.md, compressed into
 * a program:
 *
 * -# Watchdog off and LEDs usable, so that everything after this point can
 *    report a failure. Doing this first means even a total failure of the
 *    Ethernet stack still produces a visible indication.
 * -# \ref Eth_Init, which is where every hardware step lives.
 * -# The PHY identity read, before anything is asked of the datapath,
 *    because MDIO reachability is the test that makes the rest diagnosable.
 * -# \ref Eth_Start then \ref Eth_SelfTestLoopback - Tier 0.2, no cable, no
 *    PHY involvement, no link partner. If this fails, every later symptom is
 *    a consequence and the cable is a red herring.
 * -# The polling loop.
 *
 * A failure at any step does not stop the program. The loop keeps running so
 * that the LED keeps blinking and \ref App_Diag stays readable - a halted
 * target tells you far less than a running one that is reporting a fault.
 *
 * \return Never. The signature is \c int only because the C standard and the
 *         startup code expect it.
 */
int main(void)
{
    Eth_ReturnType result;

    /* Stamped first so that a debugger attached to a target that dies during
     * initialisation can still confirm it is looking at this build. */
    App_Diag.magic          = APP_DIAG_MAGIC;
    App_Diag.lastPollResult = ETH_OK;

    /* Every verdict starts at "not attempted", and that is not tidiness.
     * ETH_OK is zero and this block lives in .bss, so a stage that never ran
     * - because an earlier one faulted, say - leaves a field reading exactly
     * like success. A debugger then shows a board on which every stage
     * passed and which is deaf on the wire, and the evidence points nowhere.
     *
     * This is not hypothetical: an unaligned write to the NVIC priority
     * array once faulted inside Eth_Start(), and the diagnostic block
     * reported initialisation, both loopback self tests and the interrupt
     * self test all ETH_OK, having executed none of them. Stamping the
     * fields first makes "never reached" say so. */
    App_Diag.initResult        = ETH_E_STATE;
    App_Diag.startResult       = ETH_E_STATE;
    App_Diag.phyIdResult       = ETH_E_STATE;
    App_Diag.selfTestResult    = ETH_E_STATE;
    App_Diag.phyLoopbackResult = ETH_E_STATE;
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    App_Diag.rxIrqSelfTestResult = ETH_E_STATE;
#endif
#if (ETH_CFG_ENABLE_UDP != 0)
    App_Diag.udpBindResult  = ETH_E_STATE;
    App_Diag.udpLastTxError = ETH_OK;
#if (ETH_CFG_UDP_SELFTEST != 0)
    App_Diag.udpSelfTestResult = ETH_E_STATE;
#endif

#endif

    App_SwtDisable();
    App_LedInit();

    App_Diag.initResult = Eth_Init();


    if (App_Diag.initResult == ETH_OK)
    {
        App_ReadPhyId();
        App_Diag.startResult = Eth_Start();

        /* DIAGNOSTIC, TEMPORARY: prove the transmit pads actually reach the
         * PHY. MAC-internal loopback cannot do this - it turns around before
         * the pads. Remove once the Tx mux values are settled. */

    }
    else
    {
        /* Never attempted. Recorded as a state error rather than left at the
         * zero-initialised ETH_OK, which would read as a success. */
        App_Diag.startResult = ETH_E_STATE;
    }

    if (App_Diag.startResult == ETH_OK)
    {
        App_Diag.selfTestResult = Eth_SelfTestLoopback();

        /* Tier 0.3: the stronger test - it crosses the RMII pins. */
        App_Diag.phyLoopbackResult = Eth_SelfTestPhyLoopback();

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
        /* Tier 0.4: the only one of the three that measures the interrupt
         * rather than the datapath. Run last, so that a failure here is
         * already known not to be a datapath fault - the two above will have
         * said so. Needs no cable. */
        App_Diag.rxIrqSelfTestResult = Eth_SelfTestRxInterrupt();
#endif

#if (ETH_CFG_ENABLE_UDP != 0)
        /* After Eth_Start, so that a datagram cannot be delivered to a
         * callback before the datapath it would reply through exists. */
        App_Diag.udpBindResult = Eth_Udp_Bind((uint16_t)APP_UDP_ECHO_PORT,
                                              &App_UdpEcho);

#if (ETH_CFG_UDP_SELFTEST != 0)
        /* Tier 3: the malformed-input cases, which no host socket can send.
         * Run after the echo binding so that it also proves a second port
         * can be bound alongside one already in use. */
        /* Through a local, because App_Diag is volatile and the self test's
         * out-parameter is an ordinary uint32_t. Casting the qualifier away
         * would compile and would be a lie about the storage; copying the
         * result across afterwards costs one instruction and says what is
         * actually happening. */
        {
            uint32_t udpCase = 0UL;

            App_Diag.udpSelfTestResult = Eth_Udp_SelfTest(&udpCase);
            App_Diag.udpSelfTestCase   = udpCase;
        }
#endif
#endif
#if (ETH_CFG_ENABLE_TCP != 0)
    App_Diag.tcpListenResult  = ETH_E_STATE;
    App_Diag.tcpClient        = ETH_TCP_CONN_NONE;
    App_Diag.tcpConnectResult = ETH_E_STATE;
    App_Diag.httpListenResult = ETH_E_STATE;
#if (ETH_CFG_TCP_SELFTEST != 0)
    App_Diag.tcpSelfTestResult = ETH_E_STATE;
#endif
#endif
#if (ETH_CFG_ENABLE_DHCP != 0)
    App_Diag.dhcpSelfTestResult = ETH_E_STATE;
#endif

#if (ETH_CFG_ENABLE_TCP != 0)
#if (ETH_CFG_TCP_SELFTEST != 0)
        /* Tier A of the design document, before any real peer is let in:
         * it needs the whole connection pool to itself. */
        {
            uint32_t tcpCase = 0UL;

            App_Diag.tcpSelfTestResult = Eth_Tcp_SelfTest(&tcpCase);
            App_Diag.tcpSelfTestCase   = tcpCase;
        }
#endif
        App_Diag.tcpListenResult = Eth_Tcp_Listen((uint16_t)APP_TCP_ECHO_PORT,
                                                  &App_TcpEchoEvent);
        (void)Eth_Udp_Bind((uint16_t)APP_CONTROL_PORT, &App_Control);
        App_Diag.httpListenResult = App_Http_Init((uint16_t)APP_HTTP_PORT);
        (void)App_Client_Init();
#endif
#if (ETH_CFG_ENABLE_DHCP != 0) && (ETH_CFG_DHCP_SELFTEST != 0)
        /* D1 of the test plan. Before the link is up, so the client has
         * sent nothing real yet; it is re-initialised afterwards. */
        {
            uint32_t dhcpCase = 0UL;

            App_Diag.dhcpSelfTestResult = Eth_Dhcp_SelfTest(&dhcpCase);
            App_Diag.dhcpSelfTestCase   = dhcpCase;
        }
#endif
    }
    else
    {
        App_Diag.selfTestResult    = ETH_E_STATE;
        App_Diag.phyLoopbackResult = ETH_E_STATE;
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
        App_Diag.rxIrqSelfTestResult = ETH_E_STATE;
#endif
    }

    for (;;)
    {
        if (App_Diag.startResult == ETH_OK)
        {
            result = Eth_MainFunction();
            if (result != ETH_OK)
            {
                /* Kept rather than counted: the first distinct failure is
                 * what identifies the fault, and a counter of a repeating
                 * error adds nothing. */
                App_Diag.lastPollResult = result;
            }
        }

#if (ETH_CFG_ENABLE_TCP != 0)
        App_Http_Periodic();
#endif
        App_Snapshot();
        App_Diag.status = App_Classify();
        App_LedUpdate(App_Diag.status, App_Diag.pass);


        App_Diag.pass++;

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
        App_Diag.timeMs = Eth_Port_GetTimeMs();
        if (!Eth_Mac_RxEventPending())
        {
            App_Diag.idleWakeups++;
        }

        /* Sleep instead of spinning. The core is woken by the receive
         * interrupt and by the millisecond tick, and by nothing else - so a
         * pass of this loop happens either because a frame arrived or
         * because a millisecond went by, never because a fixed delay
         * expired. Replacing the delay is not a refinement here: with the
         * receive drain now conditional on the interrupt, a loop that merely
         * spun would still work, but it would be spending 100% of the core
         * to do it. */
        Eth_WaitForEvent();
#else
        Eth_Port_DelayUs(APP_TICK_US);
#endif
    }
}

/** \} */ /* end of group app_bringup */
