#pragma once
#include <cstdint>
#include <cstring>
#include <cstddef>

namespace dn::stun {
// One RFC 8489 binding transaction. No credentials or game identifiers go on this path.
struct Binding {
    uint8_t request[20]{0,1,0,0,0x21,0x12,0xa4,0x42};
    static unsigned word(const uint8_t* p) { return 256u*p[0]+p[1]; }
    bool mapped(const uint8_t* p, size_t n, uint8_t ip[4], unsigned& port) const {
        if (n<20 || word(p)!=0x101 || word(p+2)!=n-20 || memcmp(p+4,request+4,16)) return false;
        bool found=false;
        for (size_t i=20;i<n;) {
            if (n-i<4) return false;
            const unsigned type=word(p+i), len=word(p+i+2), padded=(len+3u)&~3u;
            i+=4;
            if (padded>n-i) return false;
            if (type==0x20) {
                if (found || len!=8 || p[i+1]!=1) return false;
                port=word(p+i+2)^0x2112;
                if (!port) return false;
                for (int j=0;j<4;++j) ip[j]=p[i+4+j]^request[4+j];
                found=true;
            }
            i+=padded;
        }
        return found;
    }
};
}
