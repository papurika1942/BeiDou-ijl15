#pragma once
#include "ztl/ztl.h"

// R138 weather port: CInPacket with kaentake's bounds-checked Decode<T> API.
// ezorsia's ZArray lacks const GetCount()/operator[], so the read helpers use
// const_cast on the buffer (the object itself is logically read-only here).
#include <cstdint>

class CInPacket {
protected:
    int m_bLoopback;
    int m_nState;
    ZArray<unsigned char> m_aRecvBuff;
    unsigned short m_uLength;
    unsigned short m_uRawSeq;
    unsigned short m_uDataLen;
    size_t m_uOffset;

    ZArray<unsigned char>& buff() const {
        return const_cast<CInPacket*>(this)->m_aRecvBuff;
    }

    uint16_t Peek2() const {
        ZArray<unsigned char>& b = buff();
        if (b.GetCount() == 0 || m_uOffset + 2 > m_uLength) {
            return 0;
        }
        return *reinterpret_cast<const uint16_t*>(&b[m_uOffset]);
    }

public:
    uint16_t Peek2Public() const { return Peek2(); }

    size_t GetOffset() const { return m_uOffset; }
    void SetOffset(size_t offset) { m_uOffset = offset; }

    bool CanRead(size_t n) const {
        return m_uOffset + n <= static_cast<size_t>(buff().GetCount());
    }

    template <typename T>
    T Decode() {
        static_assert(sizeof(T) <= 8, "Decode<T> only supports up to 8 bytes");
        if (!CanRead(sizeof(T))) return T{};
        T value = *reinterpret_cast<const T*>(&buff()[m_uOffset]);
        m_uOffset += sizeof(T);
        return value;
    }
};

static_assert(sizeof(CInPacket) == 0x18);
