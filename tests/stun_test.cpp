#include "../src/stun.h"
int main() {
    dn::stun::Binding b;
    uint8_t msg[36]{1,1,0,16,0x21,0x12,0xa4,0x42};
    msg[20]=0x80;
    msg[25]=0x20;msg[27]=8;msg[29]=1;
    msg[30]=0x33;msg[31]=0x26;
    uint8_t ip[4]{};
    unsigned port=0;
    for(unsigned i=0;i<4;++i)msg[32+i]=static_cast<uint8_t>((i+1)^msg[4+i]);
    if(!b.mapped(msg,36,ip,port) || port!=0x1234 || ip[0]!=1 || ip[3]!=4)return 1;
    for(unsigned i=0;i<36;++i)if(b.mapped(msg,i,ip,port))return 2;
    b.request[8]=1;
    if(b.mapped(msg,36,ip,port))return 3;
    b.request[8]=0;msg[27]=9;
    if(b.mapped(msg,36,ip,port))return 4;
    msg[27]=8;msg[29]=2;
    if(b.mapped(msg,36,ip,port))return 5;
    return 0;
}
