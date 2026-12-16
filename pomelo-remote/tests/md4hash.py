#!/usr/bin/env python3
"""NT 雜湊（MD4 of UTF-16LE 密碼）——OpenSSL 3 沒有 md4，自己算。用法：md4hash.py 帳號 密碼 > sam.txt（FreeRDP 的 SAM 檔：帳號:::NT雜湊:::）"""
import struct, sys
def md4(msg):
    def F(x,y,z): return (x&y)|(~x&z)
    def G(x,y,z): return (x&y)|(x&z)|(y&z)
    def H(x,y,z): return x^y^z
    def rol(v,s): v&=0xffffffff; return ((v<<s)|(v>>(32-s)))&0xffffffff
    ml=len(msg)*8; msg+=b'\x80'
    while len(msg)%64!=56: msg+=b'\0'
    msg+=struct.pack('<Q',ml)
    a,b,c,d=0x67452301,0xefcdab89,0x98badcfe,0x10325476
    for i in range(0,len(msg),64):
        X=struct.unpack('<16I',msg[i:i+64]); aa,bb,cc,dd=a,b,c,d
        for k in range(16):
            s=[3,7,11,19][k%4]; t=(a+F(b,c,d)+X[k]); a,b,c,d=d,rol(t,s),b,c
        for k in range(16):
            i2=(k%4)*4+k//4; s=[3,5,9,13][k%4]; t=(a+G(b,c,d)+X[i2]+0x5a827999); a,b,c,d=d,rol(t,s),b,c
        o=[0,8,4,12,2,10,6,14,1,9,5,13,3,11,7,15]
        for k in range(16):
            s=[3,9,11,15][k%4]; t=(a+H(b,c,d)+X[o[k]]+0x6ed9eba1); a,b,c,d=d,rol(t,s),b,c
        a=(a+aa)&0xffffffff;b=(b+bb)&0xffffffff;c=(c+cc)&0xffffffff;d=(d+dd)&0xffffffff
    return struct.pack('<4I',a,b,c,d)
assert md4(b'').hex()=='31d6cfe0d16ae931b73c59d7e0c089c0'
print('%s:::%s:::' % (sys.argv[1], md4(sys.argv[2].encode('utf-16le')).hex()))
