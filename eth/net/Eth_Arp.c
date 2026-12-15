/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Arp.c
 * \brief   Implementation of ARP request handling, reply generation and the
 *          address cache.
 *
 * \details
 * The receive path is a sequence of refusals followed by two actions. Every
 * fixed field of the packet is checked against the one value this binding
 * can carry before any variable field is read, because a packet claiming
 * six-octet protocol addresses would otherwise have its "IPv4 address" read
 * from two octets past where it really is.
 *
 * \par The cache
 * Four entries by default, each twelve octets: a four-octet protocol
 * address, a six-octet hardware address, an age and a validity flag. That is
 * exactly the size the configuration file promises, and it is no accident -
 * the flag and the age fill the two octets the compiler would otherwise
 * insert as padding after the hardware address.
 *
 * Replacement is by age, not by insertion order. Every update ages all valid
 * entries by one generation and resets the touched entry to zero, so the
 * entry evicted is the one that has gone longest without being seen. The age
 * saturates at 255 rather than wrapping: a wrap would make the oldest entry
 * look like the newest and let a single stale peer sit in the cache
 * indefinitely while live ones are evicted around it.
 */

#include "Eth_Arp.h"

#if (ETH_CFG_ENABLE_ARP != 0)

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"

/**
 * \addtogroup eth_arp
 * \{
 */

/* ====================================================================== */
/* Internal types and state                                               */
/* ====================================================================== */

/** Returned by \ref Eth_Arp_Find when no entry matches. */
#define ETH_ARP_NO_ENTRY        (0xFFU)

/** Largest age an entry can reach. Ages saturate here; they never wrap. */
#define ETH_ARP_AGE_MAX         (0xFFU)

/**
 * \brief One cached address binding.
 *
 * \details
 * Member order is chosen so the structure is exactly twelve octets on a
 * 32-bit target with no padding: a 4-octet aligned word, then six octets,
 * then the two single-octet fields that fill the tail.
 */
typedef struct
{
    Eth_Ipv4AddrType ip;    /**< Protocol address, host order.             */
    Eth_MacAddrType  mac;   /**< Hardware address that owns \c ip.         */
    uint8_t          age;   /**< Generations since last seen, saturating.  */
    bool             valid; /**< False when the slot is empty.             */
} Eth_Arp_EntryType;

/** The cache. Static storage; nothing here allocates. */
static Eth_Arp_EntryType Eth_ArpCache[ETH_CFG_ARP_CACHE_LEN];

/**
 * \brief The all-zero hardware address used as the target of a request.
 *
 * \details
 * RFC 826 leaves the target hardware address of a request undefined because
 * it is precisely the unknown being asked about. Zero is what every
 * implementation writes, and a receiver must ignore the field in a request.
 */
static const Eth_MacAddrType Eth_ArpZeroMac =
{
    { 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U }
};

/* ====================================================================== */
/* Cache management                                                       */
/* ====================================================================== */

/**
 * \brief Find the slot holding a protocol address.
 * \param[in] ip Address to find, host order.
 * \return Slot index, or ::ETH_ARP_NO_ENTRY when the address is not cached.
 */
static uint8_t Eth_Arp_Find(Eth_Ipv4AddrType ip)
{
    uint8_t found = (uint8_t)ETH_ARP_NO_ENTRY;
    uint8_t i;

    for (i = 0U; i < (uint8_t)ETH_CFG_ARP_CACHE_LEN; i++)
    {
        if (Eth_ArpCache[i].valid && (Eth_ArpCache[i].ip == ip))
        {
            found = i;
            break;
        }
    }

    return found;
}

/**
 * \brief Choose the slot a new entry should occupy.
 * \return Index of a free slot, or of the least recently seen entry.
 *
 * \details
 * A free slot is always preferred. Once the cache is full the entry with the
 * greatest age loses; ties go to the lowest index, which only matters once
 * several entries have saturated at ::ETH_ARP_AGE_MAX and by then they are
 * equally stale anyway.
 */
static uint8_t Eth_Arp_Victim(void)
{
    uint8_t victim = 0U;
    uint8_t bestAge = 0U;
    uint8_t i;

    for (i = 0U; i < (uint8_t)ETH_CFG_ARP_CACHE_LEN; i++)
    {
        if (!Eth_ArpCache[i].valid)
        {
            victim = i;
            break;
        }

        if (Eth_ArpCache[i].age > bestAge)
        {
            bestAge = Eth_ArpCache[i].age;
            victim = i;
        }
    }

    return victim;
}

/**
 * \brief Age every valid entry by one generation.
 *
 * \details
 * Called once per cache update, so "age" counts updates rather than seconds.
 * There is no timer in this stack, and a timer-free measure of staleness is
 * good enough to decide which of four entries to throw away.
 */
static void Eth_Arp_AgeAll(void)
{
    uint8_t i;

    for (i = 0U; i < (uint8_t)ETH_CFG_ARP_CACHE_LEN; i++)
    {
        if (Eth_ArpCache[i].valid &&
            (Eth_ArpCache[i].age < (uint8_t)ETH_ARP_AGE_MAX))
        {
            Eth_ArpCache[i].age++;
        }
    }
}

/**
 * \brief Merge a sender's address pair into the cache.
 *
 * \param[in] ip       Sender protocol address, host order.
 * \param[in] mac      Sender hardware address.
 * \param[in] allowNew Create an entry when none exists. RFC 826 permits this
 *                     only when the packet was addressed to this station;
 *                     see the file header for why that restriction matters
 *                     with four entries.
 */
static void Eth_Arp_Merge(Eth_Ipv4AddrType ip,
                          const Eth_MacAddrType *mac,
                          bool allowNew)
{
    uint8_t slot = Eth_Arp_Find(ip);
    uint32_t i;

    if (slot == (uint8_t)ETH_ARP_NO_ENTRY)
    {
        if (allowNew)
        {
            slot = Eth_Arp_Victim();
        }
    }

    if (slot != (uint8_t)ETH_ARP_NO_ENTRY)
    {
        Eth_Arp_AgeAll();

        Eth_ArpCache[slot].ip = ip;
        for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
        {
            Eth_ArpCache[slot].mac.octet[i] = mac->octet[i];
        }
        Eth_ArpCache[slot].age = 0U;
        Eth_ArpCache[slot].valid = true;
    }
}

/* ====================================================================== */
/* Transmit                                                               */
/* ====================================================================== */

/**
 * \brief Build and send one ARP packet.
 *
 * \param[in] oper     ::ETH_ARP_OPER_REQUEST or ::ETH_ARP_OPER_REPLY.
 * \param[in] ethDst   Ethernet destination: the requester for a reply, the
 *                     broadcast address for a request.
 * \param[in] targetHa Target hardware address field. Zero in a request.
 * \param[in] targetPa Target protocol address field, host order.
 *
 * \return ETH_OK when the packet was queued, otherwise the transmit failure.
 *
 * \details
 * The sender fields always describe this station, because this station only
 * ever speaks for itself - it is not a proxy for anyone.
 */
static Eth_ReturnType Eth_Arp_Send(uint16_t oper,
                                   const Eth_MacAddrType *ethDst,
                                   const Eth_MacAddrType *targetHa,
                                   Eth_Ipv4AddrType targetPa)
{
    Eth_ReturnType ret;
    Eth_BufferType buf;
    uint8_t *p;
    uint32_t i;
    uint16_t room;
    const Eth_MacAddrType *self = Eth_Net_GetMacAddress();

    /* Everything that could fail has been decided before the buffer is
     * taken. Once Eth_Net_BeginFrame succeeds, the only path out of this
     * function is through Eth_Net_SendFrame, so the descriptor is always
     * returned to the ring. */
    ret = Eth_Net_BeginFrame(&buf, ethDst, (uint16_t)ETH_ETHERTYPE_ARP);

    if (ret == ETH_OK)
    {
        room = (uint16_t)(buf.capacity - (uint16_t)ETH_HDR_LEN);

        if (room < (uint16_t)ETH_ARP_PACKET_LEN)
        {
            /* Unreachable with the MAC's ETH_FRAME_MAX capacity. Send the
             * bare header rather than abandon the lent buffer; a payload-less
             * ARP frame is discarded by every receiver on the segment. */
            (void)Eth_Net_SendFrame(&buf, 0U);
            Eth_Net_Count(ETH_NET_CNT_TX_ERROR);
            ret = ETH_E_TOO_LONG;
        }
        else
        {
            p = &buf.data[ETH_HDR_LEN];

            Eth_Net_WriteBe16(&p[ETH_ARP_OFF_HTYPE],
                              (uint16_t)ETH_ARP_HTYPE_ETHERNET);
            Eth_Net_WriteBe16(&p[ETH_ARP_OFF_PTYPE],
                              (uint16_t)ETH_ETHERTYPE_IPV4);
            p[ETH_ARP_OFF_HLEN] = (uint8_t)ETH_MAC_ADDR_LEN;
            p[ETH_ARP_OFF_PLEN] = (uint8_t)ETH_ARP_PLEN_IPV4;
            Eth_Net_WriteBe16(&p[ETH_ARP_OFF_OPER], oper);

            for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
            {
                p[ETH_ARP_OFF_SHA + i] = self->octet[i];
                p[ETH_ARP_OFF_THA + i] = targetHa->octet[i];
            }

            Eth_Net_WriteBe32(&p[ETH_ARP_OFF_SPA], Eth_Net_GetIpAddress());
            Eth_Net_WriteBe32(&p[ETH_ARP_OFF_TPA], targetPa);

            ret = Eth_Net_SendFrame(&buf, (uint16_t)ETH_ARP_PACKET_LEN);
        }
    }

    return ret;
}

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

void Eth_Arp_Init(void)
{
    uint8_t i;

    for (i = 0U; i < (uint8_t)ETH_CFG_ARP_CACHE_LEN; i++)
    {
        Eth_ArpCache[i].valid = false;
        Eth_ArpCache[i].age = 0U;
        Eth_ArpCache[i].ip = 0UL;
    }
}

Eth_ReturnType Eth_Arp_HandleFrame(const Eth_Net_FrameType *frame)
{
    Eth_ReturnType ret = ETH_OK;
    const uint8_t *p;
    Eth_MacAddrType senderMac;
    Eth_Ipv4AddrType senderIp;
    Eth_Ipv4AddrType targetIp;
    Eth_Ipv4AddrType selfIp;
    uint16_t oper;
    uint32_t i;
    bool forUs;

    if (frame == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else if (frame->payloadLength < (uint16_t)ETH_ARP_PACKET_LEN)
    {
        /* Short of 28 octets there is no packet, only a fragment of one.
         * Reading the sender address out of it would read whatever the
         * previous frame left in the DMA buffer. */
        Eth_Net_Count(ETH_NET_CNT_DROPPED);
        ret = ETH_E_PARAM;
    }
    else
    {
        p = frame->payload;

        /* Reject every binding but Ethernet-over-IPv4 before reading a
         * single variable-position field: the offsets of SPA, THA and TPA
         * are all derived from HLEN and PLEN, so a packet that lies about
         * them relocates the fields this code is about to read. */
        if ((Eth_Net_ReadBe16(&p[ETH_ARP_OFF_HTYPE]) !=
             (uint16_t)ETH_ARP_HTYPE_ETHERNET) ||
            (Eth_Net_ReadBe16(&p[ETH_ARP_OFF_PTYPE]) !=
             (uint16_t)ETH_ETHERTYPE_IPV4) ||
            (p[ETH_ARP_OFF_HLEN] != (uint8_t)ETH_MAC_ADDR_LEN) ||
            (p[ETH_ARP_OFF_PLEN] != (uint8_t)ETH_ARP_PLEN_IPV4))
        {
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_E_PARAM;
        }
        else
        {
            oper = Eth_Net_ReadBe16(&p[ETH_ARP_OFF_OPER]);

            for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
            {
                senderMac.octet[i] = p[ETH_ARP_OFF_SHA + i];
            }
            senderIp = Eth_Net_ReadBe32(&p[ETH_ARP_OFF_SPA]);
            targetIp = Eth_Net_ReadBe32(&p[ETH_ARP_OFF_TPA]);
            selfIp   = Eth_Net_GetIpAddress();
            forUs    = (targetIp == selfIp);

            Eth_Net_Count(ETH_NET_CNT_ARP);

            /* Three senders are never learned from:
             *  - address 0.0.0.0, used by an ARP probe to ask whether an
             *    address is free without claiming it;
             *  - a group hardware address, which no station owns and which
             *    would make this station send unicast traffic to a
             *    multicast destination;
             *  - this station's own protocol address, which is either a
             *    misconfigured peer or an attempt to take the address over.
             * The packet is still answered if it is a request, because an
             * address conflict is exactly the case a peer needs an answer
             * to in order to notice the conflict. */
            if ((senderIp != 0UL) &&
                (senderIp != selfIp) &&
                !Eth_Net_MacIsGroup(&senderMac))
            {
                Eth_Arp_Merge(senderIp, &senderMac, forUs);
            }

            if ((oper == (uint16_t)ETH_ARP_OPER_REQUEST) && forUs)
            {
                /* Unicast the reply straight back to the requester, whose
                 * hardware address is the sender field of the request. */
                ret = Eth_Arp_Send((uint16_t)ETH_ARP_OPER_REPLY,
                                   &senderMac,
                                   &senderMac,
                                   senderIp);
            }
            else
            {
                /* A reply, or a request for somebody else. Nothing is owed;
                 * anything worth keeping is already in the cache. */
                ret = ETH_OK;
            }
        }
    }

    return ret;
}

/* Reported unused: this build only ever answers ARP, it never initiates a
 * resolution, so for a long time nothing in-tree called the requester and it
 * carried an accepted-deviation suppression. Eth_Udp_Send() now calls it: a
 * datagram to an unresolved peer on this subnet sends a request and reports
 * ETH_E_NO_DATA, because with no allocator there is nowhere to hold the
 * datagram while resolution completes. */
Eth_ReturnType Eth_Arp_Announce(void)
{
    Eth_ReturnType   ret;
    Eth_Ipv4AddrType selfIp = Eth_Net_GetIpAddress();

    if (selfIp == 0UL)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        ret = Eth_Arp_Send((uint16_t)ETH_ARP_OPER_REQUEST,
                           &Eth_Net_BroadcastMac,
                           &Eth_ArpZeroMac,
                           selfIp);
    }

    return ret;
}

Eth_ReturnType Eth_Arp_SendRequest(Eth_Ipv4AddrType target)
{
    Eth_ReturnType ret;
    Eth_Ipv4AddrType selfIp = Eth_Net_GetIpAddress();

    if (selfIp == 0UL)
    {
        ret = ETH_E_STATE;
    }
    else if ((target == 0UL) || (target == selfIp))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        ret = Eth_Arp_Send((uint16_t)ETH_ARP_OPER_REQUEST,
                           &Eth_Net_BroadcastMac,
                           &Eth_ArpZeroMac,
                           target);
    }

    return ret;
}

/* Was unused for the same reason as Eth_Arp_SendRequest - the cache was only
 * ever filled, never read back, because nothing originated traffic. UDP
 * transmit reads it now, which is what made the cache load-bearing rather
 * than merely correct. */
Eth_ReturnType Eth_Arp_Lookup(Eth_Ipv4AddrType ip, Eth_MacAddrType *mac)
{
    Eth_ReturnType ret;
    uint8_t slot;
    uint32_t i;

    if ((mac == NULL) || (ip == 0UL))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        slot = Eth_Arp_Find(ip);

        if (slot == (uint8_t)ETH_ARP_NO_ENTRY)
        {
            ret = ETH_E_NO_DATA;
        }
        else
        {
            for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
            {
                mac->octet[i] = Eth_ArpCache[slot].mac.octet[i];
            }

            /* A hit is evidence the entry is still wanted, so it goes to the
             * front of the eviction queue. Only lookups and merges touch the
             * age, so an entry nobody uses drifts to the back on its own. */
            Eth_ArpCache[slot].age = 0U;
            ret = ETH_OK;
        }
    }

    return ret;
}

/** \} */ /* end of eth_arp */

#else /* ETH_CFG_ENABLE_ARP */

/**
 * ISO C requires a translation unit to contain at least one declaration, and
 * this one is empty when ARP is configured out. The typedef is never used
 * and occupies no storage.
 */
typedef int Eth_Arp_EmptyTranslationUnit;

#endif /* ETH_CFG_ENABLE_ARP */
