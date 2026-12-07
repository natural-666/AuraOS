/* ============================================================================
 * crypto.c —— AuraOS 自研密码学原语实现（全自研，零第三方代码）
 * 详见 crypto.h
 * ==========================================================================*/
#include "crypto.h"

/* ===========================================================================
 * SHA-256 (FIPS 180-4)
 * =========================================================================*/
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static uint32_t rotr(uint32_t x, int n){ return (x>>n)|(x<<(32-n)); }

void sha256_init(sha256_ctx_t *c){
    c->h[0]=0x6a09e667; c->h[1]=0xbb67ae85; c->h[2]=0x3c6ef372; c->h[3]=0xa54ff53a;
    c->h[4]=0x510e527f; c->h[5]=0x9b05688c; c->h[6]=0x1f83d9ab; c->h[7]=0x5be0cd19;
    c->len=0; c->bufn=0;
}

static void sha256_block(sha256_ctx_t *c, const uint8_t *p){
    uint32_t w[64];
    int i;
    for(i=0;i<16;i++)
        w[i]=((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
    for(i=16;i<64;i++){
        uint32_t s0=rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1=rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10);
        w[i]=w[i-16]+s0+w[i-7]+s1;
    }
    uint32_t a=c->h[0],b=c->h[1],d=c->h[2],e=c->h[3],f=c->h[4],g=c->h[5],h=c->h[6],k=c->h[7];
    for(i=0;i<64;i++){
        uint32_t S1=rotr(e,6)^rotr(e,11)^rotr(e,25);
        uint32_t ch=(e&f)^((~e)&g);
        uint32_t t1=k+S1+ch+K256[i]+w[i];
        uint32_t S0=rotr(a,2)^rotr(a,13)^rotr(a,22);
        uint32_t maj=(a&b)^(a&d)^(b&d);
        uint32_t t2=S0+maj;
        k=h; h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=d; c->h[3]+=e;
    c->h[4]+=f; c->h[5]+=g; c->h[6]+=h; c->h[7]+=k;
}

void sha256_update(sha256_ctx_t *c, const uint8_t *data, size_t len){
    c->len += (uint64_t)len*8;
    while(len){
        size_t take = 64 - c->bufn;
        if(take>len) take=len;
        for(size_t i=0;i<take;i++) c->buf[c->bufn+i]=data[i];
        c->bufn+=take; data+=take; len-=take;
        if(c->bufn==64){ sha256_block(c,c->buf); c->bufn=0; }
    }
}

void sha256_final(sha256_ctx_t *c, uint8_t out[SHA256_DIGEST]){
    uint64_t bits=c->len;
    uint8_t pad=0x80; sha256_update(c,&pad,1);
    uint8_t zero=0;
    while(c->bufn!=56) sha256_update(c,&zero,1);
    uint8_t lb[8];
    for(int i=0;i<8;i++) lb[i]=(uint8_t)(bits>>(56-i*8));
    sha256_update(c,lb,8);
    for(int i=0;i<8;i++){
        out[i*4]  =(uint8_t)(c->h[i]>>24);
        out[i*4+1]=(uint8_t)(c->h[i]>>16);
        out[i*4+2]=(uint8_t)(c->h[i]>>8);
        out[i*4+3]=(uint8_t)(c->h[i]);
    }
}

void sha256(const uint8_t *data, size_t len, uint8_t out[SHA256_DIGEST]){
    sha256_ctx_t c; sha256_init(&c); sha256_update(&c,data,len); sha256_final(&c,out);
}

/* ===========================================================================
 * HMAC-SHA256
 * =========================================================================*/
void hmac_sha256(const uint8_t *key, size_t klen,
                 const uint8_t *msg, size_t mlen,
                 uint8_t out[SHA256_DIGEST]){
    uint8_t k[SHA256_BLOCK];
    if(klen>SHA256_BLOCK){ sha256(key,klen,k); klen=SHA256_DIGEST; }
    for(size_t i=0;i<klen;i++) k[i]=key[i];
    for(size_t i=klen;i<SHA256_BLOCK;i++) k[i]=0;
    uint8_t kipad[SHA256_BLOCK], kopad[SHA256_BLOCK];
    for(int i=0;i<SHA256_BLOCK;i++){ kipad[i]=k[i]^0x36; kopad[i]=k[i]^0x5c; }
    uint8_t inner[SHA256_DIGEST];
    sha256_ctx_t c; sha256_init(&c);
    sha256_update(&c,kipad,SHA256_BLOCK);
    sha256_update(&c,msg,mlen);
    sha256_final(&c,inner);
    sha256_init(&c);
    sha256_update(&c,kopad,SHA256_BLOCK);
    sha256_update(&c,inner,SHA256_DIGEST);
    sha256_final(&c,out);
}

/* ===========================================================================
 * AES-128 (FIPS 197)
 * =========================================================================*/
/* AES S-box 运行时生成：GF(2^8) 乘法逆 + 仿射变换（权威、零查表依赖） */
static uint8_t g_sbox[256];
static int g_sbox_ready=0;
static void build_sbox(void){
    int l[256], e[256]; int gen=1;
    for(int j=0;j<256;j++){ l[gen]=j; e[j]=gen; gen = (gen<<1) ^ ((gen&0x80)?0x1b:0); }
    for(int i=0;i<256;i++){
        uint8_t inv = (i==0) ? 0 : (uint8_t)e[(255 - l[i]) % 255];
        g_sbox[i] = inv
            ^ ((inv<<1)|(inv>>7)) ^ ((inv<<2)|(inv>>6))
            ^ ((inv<<3)|(inv>>5)) ^ ((inv<<4)|(inv>>4)) ^ 0x63;
    }
    g_sbox_ready=1;
}
static uint8_t sboxf(uint8_t x){ if(!g_sbox_ready) build_sbox(); return g_sbox[x]; }

static uint32_t g_rk[44];
void aes128_set_key(const uint8_t key[AES128_KEY]){
    if(!g_sbox_ready) build_sbox();
    static const uint8_t R[10]={0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    for(int i=0;i<4;i++)
        g_rk[i]=((uint32_t)key[4*i]<<24)|((uint32_t)key[4*i+1]<<16)|
                ((uint32_t)key[4*i+2]<<8)|key[4*i+3];
    for(int i=4;i<44;i++){
        uint32_t t=g_rk[i-1];
        if(i%4==0){
            t=(t<<8)|(t>>24);
            t=(sboxf((uint8_t)(t>>24))<<24)|(sboxf((uint8_t)(t>>16))<<16)|
              (sboxf((uint8_t)(t>>8))<<8)|sboxf((uint8_t)t);
            t ^= ((uint32_t)R[i/4-1])<<24;
        }
        g_rk[i]=g_rk[i-4]^t;
    }
}

static uint32_t gf_mul2(uint32_t x){ return (x&0x80808080)?((x<<1)^0x1b1b1b1b):(x<<1); }

/* 单字节 GF(2^8) 乘法（用于 InvMixColumns） */
static uint8_t gf8_mul(uint8_t x, uint8_t y){
    uint8_t r=0;
    for(int i=0;i<8;i++){
        if(y&1) r^=x;
        uint8_t hi=x&0x80; x=(x<<1)&0xff; if(hi) x^=0x1b;
        y>>=1;
    }
    return r;
}
/* InvMixColumns 单 32 位列混合（系数 xa,xb,xc,xd 对应一列） */
static uint32_t inv_mixcol(uint32_t a,uint32_t b,uint32_t c,uint32_t d,
                           uint8_t xa,uint8_t xb,uint8_t xc,uint8_t xd){
    uint32_t r=0;
    for(int byte=0; byte<4; byte++){
        uint8_t va=(uint8_t)(a>>(24-byte*8)), vb=(uint8_t)(b>>(24-byte*8));
        uint8_t vc=(uint8_t)(c>>(24-byte*8)), vd=(uint8_t)(d>>(24-byte*8));
        uint8_t v = gf8_mul(va,xa)^gf8_mul(vb,xb)^gf8_mul(vc,xc)^gf8_mul(vd,xd);
        r |= ((uint32_t)v)<<(24-byte*8);
    }
    return r;
}

static void aes128_enc_block(const uint8_t in[16], uint8_t out[16]){
    uint32_t s[4];
    for(int i=0;i<4;i++) s[i]=((uint32_t)in[4*i]<<24)|((uint32_t)in[4*i+1]<<16)|
                                  ((uint32_t)in[4*i+2]<<8)|in[4*i+3];
    for(int r=0;r<11;r++){
        for(int i=0;i<4;i++) s[i]^=g_rk[r*4+i];
        if(r==10) break;
        uint32_t t[4];
        for(int i=0;i<4;i++){
            uint8_t A=sboxf((uint8_t)(s[i]>>24)),B=sboxf((uint8_t)(s[i]>>16));
            uint8_t C=sboxf((uint8_t)(s[i]>>8)),D=sboxf((uint8_t)s[i]);
            t[i]=((uint32_t)A<<24)|((uint32_t)B<<16)|((uint32_t)C<<8)|D;
        }
        uint32_t x0=t[0],x1=t[1],x2=t[2],x3=t[3];
        uint32_t r0=gf_mul2(x0)^gf_mul2(x1)^(x1>>24|(x1<<8))^x2^x3;
        uint32_t r1=x0^gf_mul2(x1)^gf_mul2(x2)^(x2>>24|(x2<<8))^x3;
        uint32_t r2=x0^x1^gf_mul2(x2)^gf_mul2(x3)^(x3>>24|(x3<<8));
        uint32_t r3=x0^x1^x2^gf_mul2(x3)^gf_mul2(x0)^(x0>>24|(x0<<8));
        s[0]=r0; s[1]=r1; s[2]=r2; s[3]=r3;
    }
    for(int i=0;i<4;i++){ out[4*i]=(uint8_t)(s[i]>>24); out[4*i+1]=(uint8_t)(s[i]>>16);
                          out[4*i+2]=(uint8_t)(s[i]>>8); out[4*i+3]=(uint8_t)s[i]; }
}

static void aes128_dec_block(const uint8_t in[16], uint8_t out[16]){
    static uint8_t INVS[256]={0};
    static int invready=0;
    if(!invready){
        for(int i=0;i<256;i++){ int j; for(j=0;j<256;j++) if(g_sbox[j]==(uint8_t)i){ INVS[i]=(uint8_t)j; break; } }
        invready=1;
    }
    uint32_t s[4];
    for(int i=0;i<4;i++) s[i]=((uint32_t)in[4*i]<<24)|((uint32_t)in[4*i+1]<<16)|
                                  ((uint32_t)in[4*i+2]<<8)|in[4*i+3];
    for(int r=10;r>=0;r--){
        for(int i=0;i<4;i++) s[i]^=g_rk[r*4+i];
        if(r==0) break;
        for(int i=0;i<4;i++){ uint8_t a=(uint8_t)(s[i]>>24),b=(uint8_t)(s[i]>>16),c=(uint8_t)(s[i]>>8),d=(uint8_t)s[i];
            s[i]=((uint32_t)INVS[a]<<24)|((uint32_t)INVS[b]<<16)|((uint32_t)INVS[c]<<8)|INVS[d]; }
        uint32_t A=s[0],B=s[1],C=s[2],D=s[3];
        s[0]=inv_mixcol(A,B,C,D,0x0e,0x0b,0x0d,0x09);
        s[1]=inv_mixcol(A,B,C,D,0x09,0x0e,0x0b,0x0d);
        s[2]=inv_mixcol(A,B,C,D,0x0d,0x09,0x0e,0x0b);
        s[3]=inv_mixcol(A,B,C,D,0x0b,0x0d,0x09,0x0e);
    }
    for(int i=0;i<4;i++){ out[4*i]=(uint8_t)(s[i]>>24); out[4*i+1]=(uint8_t)(s[i]>>16);
                          out[4*i+2]=(uint8_t)(s[i]>>8); out[4*i+3]=(uint8_t)s[i]; }
}

void aes128_cbc_encrypt(const uint8_t *in, uint8_t *out, size_t len, const uint8_t iv[AES128_BLOCK]){
    uint8_t chain[16]; for(int i=0;i<16;i++) chain[i]=iv[i];
    for(size_t off=0; off<len; off+=16){
        uint8_t blk[16];
        for(int i=0;i<16;i++) blk[i]=in[off+i]^chain[i];
        uint8_t e[16]; aes128_enc_block(blk,e);
        for(int i=0;i<16;i++){ out[off+i]=e[i]; chain[i]=e[i]; }
    }
}

void aes128_cbc_decrypt(const uint8_t *in, uint8_t *out, size_t len, const uint8_t iv[AES128_BLOCK]){
    uint8_t prev[16]; for(int i=0;i<16;i++) prev[i]=iv[i];
    for(size_t off=0; off<len; off+=16){
        uint8_t e[16];
        for(int i=0;i<16;i++) e[i]=in[off+i];
        uint8_t d[16]; aes128_dec_block(e,d);
        for(int i=0;i<16;i++) out[off+i]=d[i]^prev[i];
        for(int i=0;i<16;i++) prev[i]=e[i];
    }
}

/* ===========================================================================
 * 大整数模幂 (base 2^32, 小端)
 * =========================================================================*/
void bn_init(bn_t *a){ for(int i=0;i<BN_WORDS;i++) a->w[i]=0; a->n=1; }

void bn_from_bytes(bn_t *a, const uint8_t *buf, int len){
    bn_init(a);
    int wcount = (len + 3) / 4;
    if(wcount>BN_WORDS) wcount=BN_WORDS;
    for(int i=0;i<wcount;i++){
        uint32_t v=0;
        int start = len - (i+1)*4;
        for(int j=0;j<4;j++){
            int idx = start + j;
            uint8_t b = (idx>=0 && idx<len) ? buf[idx] : 0;
            v = (v<<8) | b;
        }
        a->w[i]=v;
    }
    a->n=wcount;
    while(a->n>1 && a->w[a->n-1]==0) a->n--;
}

void bn_to_bytes(const bn_t *a, uint8_t *buf, int len){
    for(int i=0;i<len;i++){
        int wi = i/4;
        int sb = 24 - (i%4)*8;
        uint32_t v = (wi<a->n) ? a->w[wi] : 0;
        buf[len-1-i] = (uint8_t)(v>>sb);
    }
}

int bn_cmp(const bn_t *a, const bn_t *b){
    int n = a->n>b->n? a->n : b->n;
    for(int i=n-1;i>=0;i--){
        uint32_t av = i<a->n? a->w[i]:0;
        uint32_t bv = i<b->n? b->w[i]:0;
        if(av>bv) return 1;
        if(av<bv) return -1;
    }
    return 0;
}

static uint64_t mul64(uint32_t a, uint32_t b){ return (uint64_t)a*b; }

void bn_mul(const bn_t *a, const bn_t *b, bn_t *out){
    static uint64_t tmp[2*BN_WORDS];
    for(int i=0;i<2*BN_WORDS;i++) tmp[i]=0;
    for(int i=0;i<a->n;i++){
        uint64_t carry=0;
        for(int j=0;j<b->n || carry;j++){
            uint64_t cur = tmp[i+j] + mul64(a->w[i], (j<b->n? b->w[j]:0)) + carry;
            tmp[i+j]=cur & 0xffffffffULL;
            carry = cur >> 32;
        }
    }
    int n=2*BN_WORDS;
    while(n>1 && tmp[n-1]==0) n--;
    out->n = n>BN_WORDS? BN_WORDS : n;
    for(int i=0;i<out->n;i++) out->w[i]=(uint32_t)tmp[i];
    for(int i=out->n;i<BN_WORDS;i++) out->w[i]=0;
}

void bn_mod(const bn_t *a, const bn_t *m, bn_t *out){
    bn_t r=*a;
    while(bn_cmp(&r,m)>=0){
        int diff = r.n - m->n;
        if(diff<0) break;
        bn_t mshift=*m;
        if(diff>0){
            for(int i=mshift.n-1;i>=0;i--) mshift.w[i+diff]=mshift.w[i];
            for(int i=0;i<diff;i++) mshift.w[i]=0;
            mshift.n = m->n + diff;
            if(mshift.n>BN_WORDS) mshift.n=BN_WORDS;
        }
        if(bn_cmp(&r,&mshift)>=0){
            int64_t borrow=0;
            for(int i=0;i<r.n;i++){
                int64_t sv=(i<mshift.n)?(int64_t)mshift.w[i]:0;
                int64_t rv=(int64_t)r.w[i]-sv-borrow;
                if(rv<0){ rv+=0x100000000ULL; borrow=1; } else borrow=0;
                r.w[i]=(uint32_t)rv;
            }
            while(r.n>1 && r.w[r.n-1]==0) r.n--;
        } else {
            int d2=diff-1;
            if(d2>=0){
                bn_t m1=*m;
                for(int i=m1.n-1;i>=0;i--) m1.w[i+d2]=m1.w[i];
                for(int i=0;i<d2;i++) m1.w[i]=0;
                m1.n=m->n+d2; if(m1.n>BN_WORDS) m1.n=BN_WORDS;
                if(bn_cmp(&r,&m1)>=0){
                    int64_t borrow=0;
                    for(int i=0;i<r.n;i++){
                        int64_t sv=(i<m1.n)?(int64_t)m1.w[i]:0;
                        int64_t rv=(int64_t)r.w[i]-sv-borrow;
                        if(rv<0){ rv+=0x100000000ULL; borrow=1; } else borrow=0;
                        r.w[i]=(uint32_t)rv;
                    }
                    while(r.n>1 && r.w[r.n-1]==0) r.n--;
                    continue;
                }
            }
            break;
        }
    }
    *out=r;
    while(out->n>1 && out->w[out->n-1]==0) out->n--;
}

void bn_modexp(const bn_t *base, const bn_t *exp, const bn_t *mod, bn_t *out){
    bn_t result; bn_init(&result); result.w[0]=1; result.n=1;
    bn_t b=*base;
    bn_t bm; bn_mod(&b,mod,&bm); b=bm;
    for(int i=0;i<exp->n;i++){
        for(int bit=0;bit<32;bit++){
            if(exp->w[i] & (1u<<bit)){
                bn_t t; bn_mul(&result,&b,&t);
                bn_t tm; bn_mod(&t,mod,&tm);
                result=tm;
            }
            bn_t t2; bn_mul(&b,&b,&t2);
            bn_t t2m; bn_mod(&t2,mod,&t2m);
            b=t2m;
        }
    }
    *out=result;
}

/* ===========================================================================
 * RSA PKCS#1 v1.5 加密
 * =========================================================================*/
int rsa_pkcs1_v15_encrypt(const rsa_pub_t *pub, const uint8_t *in, int inlen, uint8_t *out){
    int k = pub->n.n*4;
    if(k>256) k=256;
    if(k<11 || inlen>k-11) return -1;
    uint8_t em[256];
    em[0]=0x00; em[1]=0x02;
    crypto_rand(em+2, k-3-inlen);
    for(int i=2;i<k-1-inlen;i++){ if(em[i]==0) em[i]=0x01; }
    em[k-1-inlen]=0x00;
    for(int i=0;i<inlen;i++) em[k-inlen+i]=in[i];
    bn_t m; bn_from_bytes(&m, em, k);
    bn_t c; bn_modexp(&m,&pub->e,&pub->n,&c);
    bn_to_bytes(&c, out, k);
    return k;
}

/* ===========================================================================
 * X.509 / DER 解析：提取 RSA 公钥
 * =========================================================================*/
typedef struct { const uint8_t *p; int len; int pos; } der_t;

static int der_read_len(der_t *d, int *out){
    if(d->pos>=d->len) return -1;
    uint8_t b=d->p[d->pos++];
    if(b&0x80){
        int n=b&0x7f; int v=0;
        for(int i=0;i<n;i++){ if(d->pos>=d->len) return -1; v=(v<<8)|d->p[d->pos++]; }
        *out=v;
    } else *out=b;
    return 0;
}

static int der_tlv(der_t *d, uint8_t *tag, const uint8_t **body, int *blen){
    if(d->pos>=d->len) return -1;
    *tag=d->p[d->pos++];
    int l; if(der_read_len(d,&l)<0) return -1;
    if(d->pos+l>d->len) return -1;
    *body=&d->p[d->pos]; *blen=l; d->pos+=l;
    return 0;
}

static int find_rsa_key(const uint8_t *p, int len, rsa_pub_t *out){
    der_t s; s.p=p; s.len=len; s.pos=0;
    int got_n=0, got_e=0;
    while(s.pos < s.len){
        uint8_t t; const uint8_t *b; int bl;
        if(der_tlv(&s,&t,&b,&bl)<0) break;
        if(t==0x02){
            int skip=0;
            while(skip<bl-1 && b[skip]==0) skip++;
            if(!got_n){ bn_from_bytes(&out->n, b+skip, bl-skip); got_n=1; }
            else if(!got_e){ bn_from_bytes(&out->e, b+skip, bl-skip); got_e=1; break; }
        } else if(t==0x30 || t==0xa0 || t==0xa1){
            if(find_rsa_key(b,bl,out)==0 && got_e) return 0;
        }
    }
    if(got_n && got_e) return 0;
    return -1;
}

int x509_extract_rsa_pubkey(const uint8_t *der, int derlen, rsa_pub_t *out){
    bn_init(&out->n); bn_init(&out->e);
    return find_rsa_key(der, derlen, out);
}

/* ===========================================================================
 * 伪随机（自包含 xorshift，用内核时间作为熵种子；不依赖 getrandom）
 * =========================================================================*/
extern uint64_t platform_get_time_us(void);
static uint32_t g_rng_state = 0x12345678u;
static int g_rng_seeded = 0;

void crypto_rand(uint8_t *buf, size_t len){
    uint32_t s = g_rng_state;
    if(!g_rng_seeded){
        s ^= (uint32_t)(platform_get_time_us() & 0xffffffffu);
        s ^= (uint32_t)(platform_get_time_us() >> 32);
        if(s==0) s=0x9e3779b9u;
        g_rng_seeded = 1;
    }
    for(size_t i=0;i<len;i++){
        s ^= s<<13; s^=s>>17; s^=s<<5; s += (uint32_t)(i*2654435761u + 1);
        buf[i]=(uint8_t)(s ^ (s>>16));
    }
    g_rng_state = s;
}
