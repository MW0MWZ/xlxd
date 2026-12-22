//
//  cudpsocket.cpp
//  xlxd
//
//  Created by Jean-Luc Deltombe (LX3JL) on 31/10/2015.
//  Copyright © 2015 Jean-Luc Deltombe (LX3JL). All rights reserved.
//  Copyright 2026 Andy Taylor (MW0MWZ)
//
// ----------------------------------------------------------------------------
//    This file is part of xlxd.
//
//    xlxd is free software: you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation, either version 3 of the License, or
//    (at your option) any later version.
//
//    xlxd is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with Foobar.  If not, see <http://www.gnu.org/licenses/>. 
// ----------------------------------------------------------------------------

#include "main.h"
#include "cconfig.h"
#include <string.h>
#include "creflector.h"
#include "cudpsocket.h"

#ifdef __linux__
#include <linux/errqueue.h>
#endif


////////////////////////////////////////////////////////////////////////////////////////
// constructor

CUdpSocket::CUdpSocket()
{
    m_Socket = -1;
}

////////////////////////////////////////////////////////////////////////////////////////
// destructor

CUdpSocket::~CUdpSocket()
{
    if ( m_Socket != -1 )
    {
        Close();
    }
}

////////////////////////////////////////////////////////////////////////////////////////
// open & close

bool CUdpSocket::Open(uint16 uiPort)
{
    return Open(uiPort, g_Reflector.GetListenIp());
}

bool CUdpSocket::Open(uint16 uiPort, const CIp &Ip)
{
    bool open = false;

    // create socket
    m_Socket = socket(PF_INET,SOCK_DGRAM,0);
    if ( m_Socket != -1 )
    {
        // initialize sockaddr struct
        ::memset(&m_SocketAddr, 0, sizeof(struct sockaddr_in));
        m_SocketAddr.sin_family = AF_INET;
        m_SocketAddr.sin_port = htons(uiPort);
        m_SocketAddr.sin_addr.s_addr = Ip.GetAddr();

        if ( bind(m_Socket, (struct sockaddr *)&m_SocketAddr, sizeof(struct sockaddr_in)) == 0 )
        {
            fcntl(m_Socket, F_SETFL, O_NONBLOCK);

            // IP_TOS is now set per-class in Send / SendVoice via
            // SetTosIfChanged(), not once at socket open. The prior
            // blanket setsockopt here marked EVERY outgoing packet with
            // the voice DSCP, including keepalives and logins, which
            // defeated the purpose of QoS signalling.
            //
            // Reset the cached TOS state here too, in case a previously-
            // closed socket is being re-opened in the same CUdpSocket.
            // A fresh kernel socket has IP_TOS=0 and m_iCurrentTos=0 +
            // m_bTosValid=true matches that state, so the first
            // SetTosIfChanged(0) after open is a no-op cache hit.
            m_iCurrentTos = 0;
            m_bTosValid   = true;
            m_bErrorQueue = false;

            open = true;
        }
        else
        {
            close(m_Socket);
            m_Socket = -1;
        }
    }

    // done
    return open;
}

void CUdpSocket::Close(void)
{
    if ( m_Socket != -1 )
    {
        close(m_Socket);
        m_Socket = -1;
    }
}

////////////////////////////////////////////////////////////////////////////////////////
// read

int CUdpSocket::Receive(CBuffer *Buffer, CIp *Ip, int timeout)
{
    struct sockaddr_in Sin;
    fd_set FdSet;
    unsigned int uiFromLen = sizeof(struct sockaddr_in);
    int iRecvLen = -1;
    struct timeval tv;
    
    // socket valid ?
    if ( m_Socket != -1 )
    {
        // control socket, and the wake-up pipe if there is one
        int iMaxFd = m_Socket;
        FD_ZERO(&FdSet);
        FD_SET(m_Socket, &FdSet);
        if ( m_WakeFd != -1 )
        {
            FD_SET(m_WakeFd, &FdSet);
            iMaxFd = MAX(m_Socket, m_WakeFd);
        }
        tv.tv_sec = timeout / 1000;
        tv.tv_usec = (timeout % 1000) * 1000;
        if ( (select(iMaxFd + 1, &FdSet, 0, 0, &tv) > 0) &&
             (m_WakeFd != -1) && FD_ISSET(m_WakeFd, &FdSet) )
        {
            // woken by our owner: empty the pipe, then let it signal again
            char drain[16];
            while ( ::read(m_WakeFd, drain, sizeof(drain)) > 0 )
            {
            }
            m_pbWakePending->store(false);
        }
        
        // allocate buffer
        Buffer->resize(UDP_BUFFER_LENMAX);
        
        // read
        iRecvLen = (int)recvfrom(m_Socket,
            (void *)Buffer->data(), UDP_BUFFER_LENMAX,
            0, (struct sockaddr *)&Sin, &uiFromLen);
        
        // handle
        if ( iRecvLen != -1 )
        {
            // adjust buffer size
            Buffer->resize(iRecvLen);
            
            // get IP
            Ip->SetSockAddr(&Sin);
        }
    }
 
    // done
    return iRecvLen;
}

////////////////////////////////////////////////////////////////////////////////////////
// TOS class switching — applied via per-class setsockopt with caching so
// bursts of same-class sends pay the syscall only once per class switch.
// IPv4 uses IP_TOS; a future IPv6 port would need IPV6_TCLASS alongside.
//
// Always called — even when DSCP_MARKING_ENABLE is 0 in xlxd.ini. With
// marking off, SendVoice() asks for tos=0 like Send(), so every send path
// routes through here with tos=0. m_iCurrentTos starts at 0 and matches
// the kernel default for a fresh socket, so the first call is a cache
// hit; every subsequent send is also a cache hit. Result with marking
// off: zero setsockopt syscalls, so the cost of this indirection is nil.

// One-shot failure log for SetTosIfChanged. Shared across all sockets:
// a kernel that rejects an IP_TOS value will reject it for every socket,
// so a single log line per process is enough to alert the operator.
static std::atomic<bool> g_bTosErrorLogged(false);

void CUdpSocket::SetTosIfChanged(int tos)
{
    if ( m_Socket == -1 ) return;
    // Cache hit is valid only when we've confirmed the kernel actually
    // accepted the value (m_bTosValid). After a setsockopt failure the
    // cache doesn't reflect reality, and m_bTosValid being false forces
    // a retry regardless of what `tos` we're called with.
    if ( m_bTosValid && tos == m_iCurrentTos ) return;
    // IPv6: use IPPROTO_IPV6 / IPV6_TCLASS on the v6 socket.
    if ( setsockopt(m_Socket, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) == 0 )
    {
        m_iCurrentTos = tos;
        m_bTosValid   = true;
        return;
    }

    // setsockopt failed. The kernel's IP_TOS is unchanged — still whatever
    // the previous successful call (or the default 0) set it to. Mark the
    // cache invalid so the next call — with any `tos` value — misses the
    // cache check and retries the syscall. Do NOT encode the failure
    // state in m_iCurrentTos via a negative sentinel: Linux historically
    // masks the `int` argument to `u8` inside ip_setsockopt, so a value
    // of -1 becomes 0xFF (a legal TOS byte) and the retry would silently
    // succeed on that second call, leaving the wrong TOS on the wire
    // with no further diagnostic.
    int saved_errno = errno;
    m_bTosValid = false;

    // Log once per process on first failure. Common causes: bad socket
    // state (EBADF), kernel seccomp/SELinux policy rejecting IP_TOS
    // (EPERM), or an invalid value (EINVAL) — the last only possible
    // if DSCP_VALUE got past the xlxd.ini range check somehow
    // (e.g. direct call with out-of-range `tos`).
    //
    // strerror() is not thread-safe on all platforms, but the exchange()
    // gate ensures at most one thread reaches this branch on first
    // failure. A garbled first-failure log line is the worst outcome;
    // strerror_r() would eliminate the theoretical race if this ever
    // becomes a concern. All subsequent failures skip the log entirely.
    if ( !g_bTosErrorLogged.exchange(true) )
    {
        std::cout << "Warning: setsockopt(IP_TOS=" << tos
                  << ") failed: errno=" << saved_errno
                  << " (" << ::strerror(saved_errno) << ") — "
                  << "QoS marking may be wrong on this kernel; "
                  << "subsequent calls will retry per-send" << std::endl;
    }
}

////////////////////////////////////////////////////////////////////////////////////////
// ICMP errors for packets sent from this socket
//
// With the error queue on, the kernel keeps the ICMP errors that come back
// for our own packets, and ReceiveError() reads them. This needs no
// privilege, unlike a raw ICMP socket.

bool CUdpSocket::EnableErrorQueue(void)
{
#ifdef IP_RECVERR
    int on = 1;
    if ( (m_Socket != -1) &&
         (setsockopt(m_Socket, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) == 0) )
    {
        m_bErrorQueue = true;
    }
#endif
    return m_bErrorQueue;
}

// Returns the ICMP type of the next queued error and sets Ip to where the
// packet that caused it was sent, 0 for an error that did not come from
// ICMP, or -1 when the queue is empty. Never blocks.

int CUdpSocket::ReceiveError(CIp *Ip)
{
    int type = -1;

#ifdef IP_RECVERR
    if ( (m_Socket != -1) && m_bErrorQueue )
    {
        struct sockaddr_in Sin;
        char control[512];
        struct msghdr msg;

        ::memset(&Sin, 0, sizeof(Sin));
        ::memset(&msg, 0, sizeof(msg));
        msg.msg_name = &Sin;
        msg.msg_namelen = sizeof(Sin);
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);

        // no data buffer, only the error report is wanted
        if ( ::recvmsg(m_Socket, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) != -1 )
        {
            type = 0;
            for ( struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg) )
            {
                if ( (cmsg->cmsg_level == IPPROTO_IP) && (cmsg->cmsg_type == IP_RECVERR) )
                {
                    struct sock_extended_err ee;
                    ::memcpy(&ee, CMSG_DATA(cmsg), sizeof(ee));
                    if ( (ee.ee_origin == SO_EE_ORIGIN_ICMP) &&
                         (msg.msg_namelen >= sizeof(Sin)) && (Sin.sin_family == AF_INET) )
                    {
                        type = ee.ee_type;
                        Ip->SetSockAddr(&Sin);
                    }
                }
            }
        }
    }
#else
    (void)Ip;
#endif
    return type;
}

// sendto() on our socket. With the error queue on, a send can fail once
// with the error an earlier packet to some other station drew, so that
// send is repeated: the failed call has cleared the error.

int CUdpSocket::SendTo(const void *data, size_t len, int flags, const struct sockaddr *to, socklen_t tolen)
{
    int result = (int)::sendto(m_Socket, data, len, flags, to, tolen);
    if ( (result == -1) && m_bErrorQueue && (errno != EAGAIN) && (errno != EWOULDBLOCK) )
    {
        result = (int)::sendto(m_Socket, data, len, flags, to, tolen);
    }
    return result;
}

////////////////////////////////////////////////////////////////////////////////////////
// write — signalling (keepalives, logins, acks, disconnects).
// DSCP 0 / best-effort so the voice class gets scheduled ahead of these
// on any hop that respects DSCP.

int CUdpSocket::Send(const CBuffer &Buffer, const CIp &Ip)
{
    if ( m_Socket == -1 ) return -1;
    SetTosIfChanged(0);
    CIp temp(Ip);
    return (int)SendTo(
           (void *)Buffer.data(), Buffer.size(),
           0, (struct sockaddr *)temp.GetSockAddr(), sizeof(struct sockaddr_in));
}

int CUdpSocket::Send(const char *Buffer, const CIp &Ip)
{
    if ( m_Socket == -1 ) return -1;
    SetTosIfChanged(0);
    CIp temp(Ip);
    return (int)SendTo(
           (void *)Buffer, ::strlen(Buffer),
           0, (struct sockaddr *)temp.GetSockAddr(), sizeof(struct sockaddr_in));
}

int CUdpSocket::Send(const CBuffer &Buffer, const CIp &Ip, uint16 destport)
{
    if ( m_Socket == -1 ) return -1;
    SetTosIfChanged(0);
    CIp temp(Ip);
    temp.GetSockAddr()->sin_port = htons(destport);
    return (int)SendTo(
                         (void *)Buffer.data(), Buffer.size(),
                         0, (struct sockaddr *)temp.GetSockAddr(), sizeof(struct sockaddr_in));
}

int CUdpSocket::Send(const char *Buffer, const CIp &Ip, uint16 destport)
{
    if ( m_Socket == -1 ) return -1;
    SetTosIfChanged(0);
    CIp temp(Ip);
    temp.GetSockAddr()->sin_port = htons(destport);
    return (int)SendTo(
                         (void *)Buffer, ::strlen(Buffer),
                         0, (struct sockaddr *)temp.GetSockAddr(), sizeof(struct sockaddr_in));
}

////////////////////////////////////////////////////////////////////////////////////////
// write - voice packets with DSCP marking

// Voice TOS from xlxd.ini, read on every voice packet so a reload
// takes effect straight away. -1 means marking is off.
static int VoiceTos(void)
{
    int tos = g_Config.GetVoiceTos();
    return (tos < 0) ? 0 : tos;
}

int CUdpSocket::SendVoice(const CBuffer &Buffer, const CIp &Ip)
{
    if ( m_Socket == -1 ) return -1;
    SetTosIfChanged(VoiceTos());        // voice class — marked DSCP_VALUE

    CIp temp(Ip);
    int result;
    int retries = 0;
    do
    {
        result = (int)SendTo(
               (void *)Buffer.data(), Buffer.size(),
               0, (struct sockaddr *)temp.GetSockAddr(), sizeof(struct sockaddr_in));
        int saved_errno = errno;
        if ( result == -1 && saved_errno == EAGAIN && retries < 5 )
        {
            usleep(1000);  // 1ms backoff to let kernel flush send buffer
            // TOS persists across retries — no need to re-call SetTosIfChanged.
            retries++;
        }
        else
        {
            break;
        }
    } while ( true );

    return result;
}

int CUdpSocket::SendVoice(const CBuffer &Buffer, const CIp &Ip, uint16 destport)
{
    if ( m_Socket == -1 ) return -1;
    SetTosIfChanged(VoiceTos());        // voice class — marked DSCP_VALUE

    CIp temp(Ip);
    temp.GetSockAddr()->sin_port = htons(destport);
    int result;
    int retries = 0;
    do
    {
        result = (int)SendTo(
                         (void *)Buffer.data(), Buffer.size(),
                         0, (struct sockaddr *)temp.GetSockAddr(), sizeof(struct sockaddr_in));
        int saved_errno = errno;
        if ( result == -1 && saved_errno == EAGAIN && retries < 5 )
        {
            usleep(1000);
            retries++;
        }
        else
        {
            break;
        }
    } while ( true );

    return result;
}

////////////////////////////////////////////////////////////////////////////////////////
// write - one voice packet to many stations
//
// Sends Buffer to every address in Ips, Repeat times each, except the one
// equal to *Skip (the station the audio came from; NULL to skip none).
// On Linux the packets go to the kernel in batches, one system call for up
// to UDP_SEND_BATCH of them instead of one each.

void CUdpSocket::SendVoiceToAll(const CBuffer &Buffer, const std::vector<CIp> &Ips, const CIp *Skip, int Repeat)
{
    if ( m_Socket == -1 ) return;

#if defined(__linux__)
    SetTosIfChanged(VoiceTos());        // voice class — marked DSCP_VALUE

    struct sockaddr_in  addrs[UDP_SEND_BATCH];
    struct mmsghdr      msgs[UDP_SEND_BATCH];
    struct iovec        iov;
    unsigned int        count = 0;

    iov.iov_base = (void *)Buffer.data();
    iov.iov_len = Buffer.size();

    for ( size_t i = 0; i <= Ips.size(); i++ )
    {
        // queue this station, the pass after the last one only flushes
        if ( (i < Ips.size()) && !((Skip != NULL) && (*Skip == Ips[i])) )
        {
            for ( int r = 0; r < Repeat; r++ )
            {
                ::memset(&addrs[count], 0, sizeof(struct sockaddr_in));
                addrs[count].sin_family = AF_INET;
                addrs[count].sin_addr.s_addr = Ips[i].GetAddr();
                addrs[count].sin_port = Ips[i].GetPort();
                ::memset(&msgs[count], 0, sizeof(struct mmsghdr));
                msgs[count].msg_hdr.msg_name = &addrs[count];
                msgs[count].msg_hdr.msg_namelen = sizeof(struct sockaddr_in);
                msgs[count].msg_hdr.msg_iov = &iov;
                msgs[count].msg_hdr.msg_iovlen = 1;
                count++;
                if ( count == UDP_SEND_BATCH )
                {
                    SendBatch(msgs, count);
                    count = 0;
                }
            }
        }
    }
    if ( count > 0 )
    {
        SendBatch(msgs, count);
    }
#else
    for ( size_t i = 0; i < Ips.size(); i++ )
    {
        if ( !((Skip != NULL) && (*Skip == Ips[i])) )
        {
            for ( int r = 0; r < Repeat; r++ )
            {
                SendVoice(Buffer, Ips[i]);
            }
        }
    }
#endif
}

#if defined(__linux__)
// Hands a batch to the kernel. The kernel stops at the first packet it
// cannot take: on a full send buffer that packet is tried again a few times,
// as SendVoice() does, any other failure drops that one packet, and the rest
// of the batch is still sent.

void CUdpSocket::SendBatch(struct mmsghdr *msgs, unsigned int count)
{
    unsigned int done = 0;
    int retries = 0;

    while ( done < count )
    {
        int sent = ::sendmmsg(m_Socket, &msgs[done], count - done, 0);
        if ( sent > 0 )
        {
            done += sent;
            retries = 0;
        }
        else if ( (sent == -1) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)) && (retries < 5) )
        {
            usleep(1000);  // 1ms backoff to let kernel flush send buffer
            retries++;
        }
        else if ( (sent == -1) && (errno == EINTR) )
        {
            // try again
        }
        else
        {
            // this packet cannot be sent, go on with the next
            done++;
            retries = 0;
        }
    }
}
#endif

void CUdpSocket::LogDscpStatus(void)
{
    // DSCP_VALUE is range checked when xlxd.ini is read
    int tos = g_Config.GetVoiceTos();
    if ( tos >= 0 )
    {
        std::cout << "Voice packets marked DSCP " << (tos >> 2)
                  << "; signalling packets unmarked (BE)" << std::endl;
    }
    else
    {
        std::cout << "Voice packets not marked, DSCP marking is off" << std::endl;
    }
}


