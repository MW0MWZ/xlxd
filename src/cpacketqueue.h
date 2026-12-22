//
//  cpacketqueue.h
//  xlxd
//
//  Created by Jean-Luc Deltombe (LX3JL) on 02/11/2015.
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

#ifndef cpacketqueue_h
#define cpacketqueue_h

#include <mutex>
#include <condition_variable>
#include <chrono>
#include "cpacket.h"
#include "cclient.h"

////////////////////////////////////////////////////////////////////////////////////////

////////////////////////////////////////////////////////////////////////////////////////
// CPacketQueue

class CClient;

class CPacketQueue : public std::queue<CPacket *>
{
public:
    // constructor
    CPacketQueue() {};
    
    // destructor
    ~CPacketQueue() {};
    
    // lock
    void Lock()                 { m_Mutex.lock(); }
    void Unlock()               { m_Mutex.unlock(); }

    // add a packet and wake the thread waiting in WaitForPacket().
    // Call it with the queue locked, like every other access.
    void push(CPacket *packet)  { std::queue<CPacket *>::push(packet); m_Condition.notify_one(); }

    // sleep until the queue holds a packet, Wake() is called or ms
    // milliseconds have passed. Returns at once if a packet is waiting.
    // Call it with the queue unlocked.
    void WaitForPacket(int ms)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        if ( empty() )
        {
            m_Condition.wait_for(lock, std::chrono::milliseconds(ms));
        }
    }
    void Wake(void)             { m_Condition.notify_all(); }
    
protected:
    std::mutex              m_Mutex;
    std::condition_variable m_Condition;
};

////////////////////////////////////////////////////////////////////////////////////////
#endif /* cpacketqueue_h */
