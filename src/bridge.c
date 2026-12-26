/*
 * lookcam-bridge: ThroughTek/CS2 PPCS P2P -> H.264/H.265 elementary stream.
 *
 * Loads the camera vendor's own libPPCS_API.so (Android/bionic, armhf) and
 * drives it from a glibc armhf process. A small bionic->glibc compatibility
 * shim is defined IN THIS EXECUTABLE (compiled with -rdynamic) so the shim
 * symbols interpose ONLY for the dlopen'd PPCS library; glibc internals use
 * private lock symbols and are unaffected.
 *
 * Command framing (reverse-engineered from libLuPPCSParseTool.so encodeData):
 *   [0:4]   magic   A0 AF AF AF              (LE 0xAFAFAFA0)
 *   [4]     0x00
 *   [5]     code    (1 byte)
 *   [6:14]  int64 LE  = unix_seconds + code*3600
 *   [14:22] 8 zero bytes
 *   [22:26] uint32 LE jsonLen
 *   [26:..] json
 *   [..+4]  trailer F4 F3 F2 F1              (LE 0xF1F2F3F4)
 * Responses on channel 1 use the same framing with plaintext JSON inside.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ----------------------------------------------------------------------- */
/* bionic -> glibc compatibility shim (interposes only for the PPCS lib)   */
/* ----------------------------------------------------------------------- */

extern int *__errno_location(void);
int *__errno(void) { return __errno_location(); }

/* fortify (_chk) variants -> plain libc */
void *__memcpy_chk(void *d, const void *s, size_t n, size_t dl){ (void)dl; return memcpy(d,s,n); }
char *__strcpy_chk(char *d, const char *s, size_t dl){ (void)dl; return strcpy(d,s); }
char *__strchr_chk(const char *s, int c, size_t sl){ (void)sl; return strchr(s,c); }
size_t __strlen_chk(const char *s, size_t sl){ (void)sl; return strlen(s); }
char *__strncpy_chk2(char *d, const char *s, size_t n, size_t dl, size_t sl){ (void)dl;(void)sl; return strncpy(d,s,n); }
int __vsnprintf_chk(char *d, size_t n, int flag, size_t sl, const char *fmt, va_list ap){ (void)flag;(void)sl; return vsnprintf(d,n,fmt,ap); }
int __vsprintf_chk(char *d, int flag, size_t sl, const char *fmt, va_list ap){ (void)flag;(void)sl; return vsprintf(d,fmt,ap); }

/* FD_SET / FD_ISSET fortified variants */
void __FD_SET_chk(int fd, fd_set *s, size_t sz){ (void)sz; FD_SET(fd,s); }
int  __FD_ISSET_chk(int fd, fd_set *s, size_t sz){ (void)sz; return FD_ISSET(fd,s); }

/* ARM EABI runtime helpers (bionic names) */
void *__aeabi_memcpy(void *d, const void *s, size_t n){ return memcpy(d,s,n); }
void *__aeabi_memcpy8(void *d, const void *s, size_t n){ return memcpy(d,s,n); }
void  __aeabi_memclr(void *d, size_t n){ memset(d,0,n); }
void  __aeabi_memclr4(void *d, size_t n){ memset(d,0,n); }
void  __aeabi_memclr8(void *d, size_t n){ memset(d,0,n); }

/* ---- semaphore shim: bionic sem_t is 4 bytes; store a real sem_t* in it -- */
static int (*real_sem_init)(sem_t*,int,unsigned);
static int (*real_sem_post)(sem_t*);
static int (*real_sem_wait)(sem_t*);
static int (*real_sem_trywait)(sem_t*);
static int (*real_sem_timedwait)(sem_t*,const struct timespec*);
static int (*real_sem_destroy)(sem_t*);

int sem_init(sem_t *s, int pshared, unsigned value){
    sem_t *r = (sem_t*)malloc(sizeof(sem_t));
    int rc = real_sem_init(r, pshared, value);
    *(void**)s = r;
    return rc;
}
int sem_post(sem_t *s){ return real_sem_post(*(sem_t**)s); }
int sem_wait(sem_t *s){ return real_sem_wait(*(sem_t**)s); }
int sem_trywait(sem_t *s){ return real_sem_trywait(*(sem_t**)s); }
int sem_timedwait(sem_t *s, const struct timespec *t){ return real_sem_timedwait(*(sem_t**)s, t); }
int sem_destroy(sem_t *s){ sem_t *r=*(sem_t**)s; int rc=real_sem_destroy(r); free(r); return rc; }

/* ---- mutex shim: bionic pthread_mutex_t is 4 bytes, no init call ------- */
/* map mutex address -> real glibc mutex, lazily, guarded by one real mutex */
static int (*real_mutex_lock)(pthread_mutex_t*);
static int (*real_mutex_unlock)(pthread_mutex_t*);
static int (*real_mutex_init)(pthread_mutex_t*, const pthread_mutexattr_t*);

#define MTAB 4096
static struct { void *key; pthread_mutex_t *real; } mtab[MTAB];
static pthread_mutex_t mtab_guard = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t *map_mutex(void *key){
    pthread_mutex_t *r = NULL;
    real_mutex_lock(&mtab_guard);
    unsigned h = ((uintptr_t)key >> 3) % MTAB;
    for (unsigned i=0;i<MTAB;i++){
        unsigned j=(h+i)%MTAB;
        if (mtab[j].key==key){ r=mtab[j].real; break; }
        if (mtab[j].key==NULL){
            pthread_mutex_t *m=(pthread_mutex_t*)malloc(sizeof(pthread_mutex_t));
            pthread_mutexattr_t a; pthread_mutexattr_init(&a);
            pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
            real_mutex_init(m,&a);
            mtab[j].key=key; mtab[j].real=m; r=m; break;
        }
    }
    real_mutex_unlock(&mtab_guard);
    return r;
}
int pthread_mutex_lock(pthread_mutex_t *m){
    if (m==&mtab_guard) return real_mutex_lock(m);
    return real_mutex_lock(map_mutex(m));
}
int pthread_mutex_unlock(pthread_mutex_t *m){
    if (m==&mtab_guard) return real_mutex_unlock(m);
    return real_mutex_unlock(map_mutex(m));
}

/* extra bionic symbols needed by libLuPPCSParseTool.so */
int  __android_log_print(int p, const char *t, const char *f, ...){ (void)p;(void)t;(void)f; return 0; }
void __assert2(const char *a,int b,const char *c,const char *d){ (void)a;(void)b;(void)c;(void)d; abort(); }
void *dl_unwind_find_exidx(void *pc, int *pcount){ (void)pc; if(pcount)*pcount=0; return 0; }
void *__memset_chk(void *d,int c,size_t n,size_t dl){ (void)dl; return memset(d,c,n); }
char __sF[1024];  /* bionic stdio table placeholder (unused on happy paths) */

__attribute__((constructor))
static void shim_init(void){
    real_sem_init     = dlsym(RTLD_NEXT,"sem_init");
    real_sem_post     = dlsym(RTLD_NEXT,"sem_post");
    real_sem_wait     = dlsym(RTLD_NEXT,"sem_wait");
    real_sem_trywait  = dlsym(RTLD_NEXT,"sem_trywait");
    real_sem_timedwait= dlsym(RTLD_NEXT,"sem_timedwait");
    real_sem_destroy  = dlsym(RTLD_NEXT,"sem_destroy");
    real_mutex_lock   = dlsym(RTLD_NEXT,"pthread_mutex_lock");
    real_mutex_unlock = dlsym(RTLD_NEXT,"pthread_mutex_unlock");
    real_mutex_init   = dlsym(RTLD_NEXT,"pthread_mutex_init");
}

/* recvfrom interceptor: dump incoming packets that contain app frames/result */
static ssize_t (*real_recvfrom)(int,void*,size_t,int,struct sockaddr*,socklen_t*);
static int g_rx_dump=0;
static FILE* g_rx_file=NULL;

/* --- live H.264 de-framer for video channel 0 (seq-ordered, drop-corrupt) --- */
static int g_stream=0;
static unsigned char *g_sb=NULL; static size_t g_sblen=0, g_sbcap=0;
static long g_vframes=0, g_vbytes=0, g_dropped=0, g_gaps=0;
static int g_corrupt=0;                 /* a gap happened; drop until next keyframe */

/* reorder ring indexed by the 1-byte transport sequence (header byte 7) */
#define NSLOT 256
static unsigned char *rb_buf[NSLOT];
static int rb_len[NSLOT], rb_cap[NSLOT], rb_valid[NSLOT];
static int rb_next=-1, rb_ahead=0;

/* emit one de-framed app frame as H.264 Annex-B (or drop it while resyncing) */
static void emit_or_drop(const unsigned char*f,size_t n){
    size_t i; int found=0;
    for(i=0;i+4<=n;i++){ if(f[i]==0&&f[i+1]==0&&f[i+2]==0&&f[i+3]==1){found=1;break;} }
    if(!found) return;
    int nal=f[i+4]&0x1f; int key=(nal==7||nal==5);   /* SPS or IDR = resync point */
    if(g_corrupt){ if(key) g_corrupt=0; else { g_dropped++; return; } }
    size_t len=n-i; const unsigned char*p=f+i; size_t off=0;
    while(off<len){ ssize_t w=write(1,p+off,len-off); if(w<=0) return; off+=w; }
    g_vframes++; g_vbytes+=len;
}

/* feed in-order app bytes to the frame splitter (frames start with 01 af af af) */
static void assembler_feed(const unsigned char*payload,size_t n){
    if(!g_sb){ g_sbcap=8*1024*1024; g_sb=malloc(g_sbcap); }
    if(g_sblen+n>g_sbcap) g_sblen=0;
    memcpy(g_sb+g_sblen,payload,n); g_sblen+=n;
    for(;;){
        size_t a=(size_t)-1,i;
        for(i=0;i+4<=g_sblen;i++){ if(g_sb[i]==0x01&&g_sb[i+1]==0xaf&&g_sb[i+2]==0xaf&&g_sb[i+3]==0xaf){a=i;break;} }
        if(a==(size_t)-1) return;
        size_t b=(size_t)-1;
        for(i=a+4;i+4<=g_sblen;i++){ if(g_sb[i]==0x01&&g_sb[i+1]==0xaf&&g_sb[i+2]==0xaf&&g_sb[i+3]==0xaf){b=i;break;} }
        if(b==(size_t)-1){ if(a>0){ memmove(g_sb,g_sb+a,g_sblen-a); g_sblen-=a; } return; }
        emit_or_drop(g_sb+a,b-a);
        memmove(g_sb,g_sb+b,g_sblen-b); g_sblen-=b;
    }
}
static void drain_inorder(void){
    while(rb_valid[rb_next]){
        assembler_feed(rb_buf[rb_next],rb_len[rb_next]);
        rb_valid[rb_next]=0; rb_ahead--;
        rb_next=(rb_next+1)&0xff;
    }
}
/* one channel-0 transport packet (p = raw incl 8-byte header; n>8) */
static void ch0_packet(const unsigned char*p,size_t n){
    int s=p[7]; int pl=(int)n-8;
    if(rb_next<0) rb_next=s;
    if(((s-rb_next)&0xff)>=128) return;         /* already consumed (late dup) */
    if(pl>rb_cap[s]){ free(rb_buf[s]); rb_buf[s]=malloc(pl>0?pl:1); rb_cap[s]=pl; }
    memcpy(rb_buf[s],p+8,pl); rb_len[s]=pl;
    if(!rb_valid[s]){ rb_valid[s]=1; rb_ahead++; }
    drain_inorder();
    if(rb_ahead>48 && !rb_valid[rb_next]){       /* stuck on a lost packet: skip + resync */
        int g=0; while(!rb_valid[rb_next] && g<256){ rb_next=(rb_next+1)&0xff; g++; }
        g_corrupt=1; g_gaps++;
        drain_inorder();
    }
}

ssize_t recvfrom(int fd,void*buf,size_t n,int fl,struct sockaddr*sa,socklen_t*sl){
    if(!real_recvfrom) real_recvfrom=dlsym(RTLD_NEXT,"recvfrom");
    ssize_t r=real_recvfrom(fd,buf,n,fl,sa,sl);
    if(g_stream && r>8){ unsigned char*b=buf;
        if(b[0]==0xf1&&b[1]==0xd0&&b[4]==0xd1&&b[5]==0x00) ch0_packet(b,(size_t)r);
    }
    if(g_rx_dump>=2 && r>0 && g_rx_file){ unsigned int L=(unsigned)r; fwrite(&L,4,1,g_rx_file); fwrite(buf,1,r,g_rx_file); }
    if(g_rx_dump && r>0){
        unsigned char*b=buf; int kind=0;
        for(ssize_t i=0;i+4<=r;i++){ if(b[i]==0xa0&&b[i+1]==0xaf&&b[i+2]==0xaf&&b[i+3]==0xaf){kind=1;break;} }
        if(!kind) for(ssize_t i=0;i+6<=r;i++){ if(memcmp(b+i,"result",6)==0){kind=2;break;} }
        if(!kind) for(ssize_t i=0;i+3<=r;i++){ if(b[i]=='c'&&b[i+1]=='m'&&b[i+2]=='d'){kind=3;break;} }
        if(kind){ char ip[32]="?"; if(sa&&sa->sa_family==AF_INET){ struct sockaddr_in*in=(void*)sa; unsigned a=ntohl(in->sin_addr.s_addr); snprintf(ip,sizeof(ip),"%u.%u.%u.%u:%u",(a>>24)&255,(a>>16)&255,(a>>8)&255,a&255,ntohs(in->sin_port)); }
            fprintf(stderr,"[RX %s len=%zd k=%d] ",ip,r,kind);
            for(ssize_t i=0;i<r&&i<140;i++) fputc((b[i]>=32&&b[i]<127)?b[i]:'.',stderr);
            fprintf(stderr,"\n"); }
    }
    return r;
}

/* ----------------------------------------------------------------------- */
/* PPCS API                                                                */
/* ----------------------------------------------------------------------- */
static int (*PPCS_Initialize)(const char*);
static int (*PPCS_Connect)(const char*, char, int);
static int (*PPCS_ConnectByServer)(const char*, char, int, const char*);
static int (*PPCS_Write)(int, char, const char*, int);
static int (*PPCS_Read)(int, char, char*, int*, int);
static int (*PPCS_Close)(int);
static int (*PPCS_Check)(int, void*);
static int (*PPCS_PktSend)(int, char, const char*, int);
static int (*PPCS_PktRecv)(int, char, char*, int*, int);
static int (*PPCS_GetAPIVersion)(void);
static unsigned char* (*vendor_encodeData)(const char*, int, int*, int);

static void loadppcs(const char *path){
    void *h = dlopen(path, RTLD_NOW|RTLD_GLOBAL);
    if (!h){ fprintf(stderr,"dlopen failed: %s\n", dlerror()); exit(2); }
    PPCS_Initialize      = dlsym(h,"PPCS_Initialize");
    PPCS_Connect         = dlsym(h,"PPCS_Connect");
    PPCS_ConnectByServer = dlsym(h,"PPCS_ConnectByServer");
    PPCS_Write           = dlsym(h,"PPCS_Write");
    PPCS_Read            = dlsym(h,"PPCS_Read");
    PPCS_Close           = dlsym(h,"PPCS_Close");
    PPCS_Check           = dlsym(h,"PPCS_Check");
    PPCS_PktSend         = dlsym(h,"PPCS_PktSend");
    PPCS_PktRecv         = dlsym(h,"PPCS_PktRecv");
    PPCS_GetAPIVersion   = dlsym(h,"PPCS_GetAPIVersion");
    if(!PPCS_Initialize||!PPCS_Connect||!PPCS_Write||!PPCS_Read){
        fprintf(stderr,"missing PPCS symbols\n"); exit(2);
    }
}

/* build a command frame around a json string */
static int frame_cmd(const char *json, int code, unsigned char *out, int outcap){
    int jl = (int)strlen(json);
    int total = jl + 30;
    if (total > outcap) return -1;
    memset(out, 0, total);
    out[0]=0xA0; out[1]=0xAF; out[2]=0xAF; out[3]=0xAF;
    out[4]=0x00;
    out[5]=(unsigned char)code;
    struct timeval tv; gettimeofday(&tv,NULL);
    int64_t ts = (int64_t)tv.tv_sec + (int64_t)code*3600;
    memcpy(out+6, &ts, 8);
    /* out[14..21] zero */
    uint32_t len = (uint32_t)jl;
    memcpy(out+22, &len, 4);
    memcpy(out+26, json, jl);
    out[26+jl]=0xF4; out[27+jl]=0xF3; out[28+jl]=0xF2; out[29+jl]=0xF1;
    return total;
}

static void hexdump(const unsigned char *b, int n){
    for (int i=0;i<n;i+=16){
        fprintf(stderr,"    %04x: ",i);
        for (int j=0;j<16;j++){ if(i+j<n) fprintf(stderr,"%02x ",b[i+j]); else fprintf(stderr,"   "); }
        fprintf(stderr," |");
        for (int j=0;j<16 && i+j<n;j++){ unsigned char c=b[i+j]; fputc((c>=32&&c<127)?c:'.',stderr); }
        fprintf(stderr,"|\n");
    }
}

static const char* envs(const char*k,const char*d){ const char*v=getenv(k); return v?v:d; }
static int envi(const char*k,int d){ const char*v=getenv(k); return v?atoi(v):d; }

int main(int argc, char **argv){
    const char *lib    = envs("PPCS_LIB","/app/libs/libPPCS_API.so");
    const char *did    = envs("DID","");
    const char *initstr= envs("INIT_STRING","");
    const char *mode   = envs("MODE","connect");
    g_rx_dump          = envi("RXDUMP",0);
    if(g_rx_dump>=2){ const char*rf=envs("RXFILE","/work/rx.bin"); g_rx_file=fopen(rf,"wb"); }
    g_stream           = (strcmp(mode,"stream")==0);
    int lan            = envi("LAN",1);
    int carg           = envi("CARG",0);
    int code           = envi("CODE",0);

    loadppcs(lib);
    /* optionally load vendor parse tool for real encodeData */
    const char *lib2 = getenv("PARSE_LIB");
    if (lib2){
        void *h2 = dlopen(lib2, RTLD_LAZY|RTLD_GLOBAL);
        if (!h2) fprintf(stderr,"[!] dlopen parse lib: %s\n", dlerror());
        else { vendor_encodeData = dlsym(h2,"_Z10encodeDataPKciPii");
               fprintf(stderr,"[*] vendor_encodeData=%p\n",(void*)vendor_encodeData); }
    }

    if (strcmp(mode,"enctest")==0){
        const char *j = envs("ENCJSON","{\"pwd\":\"123456\",\"cmd\":\"LoginDev\"}");
        int outlen=0; unsigned char *vf=NULL;
        if (vendor_encodeData){ vf = vendor_encodeData(j,(int)strlen(j),&outlen,code);
            fprintf(stderr,"[*] vendor encodeData(code=%d) outlen=%d:\n",code,outlen);
            if(vf&&outlen>0) hexdump(vf,outlen>200?200:outlen); }
        unsigned char myf[2048]; int ml=frame_cmd(j,code,myf,sizeof(myf));
        fprintf(stderr,"[*] my frame_cmd len=%d:\n",ml); hexdump(myf,ml>200?200:ml);
        if (vf&&outlen==ml&&memcmp(vf,myf,ml)==0) fprintf(stderr,"[+] FRAMES IDENTICAL\n");
        else fprintf(stderr,"[!] frames differ\n");
        return 0;
    }

    fprintf(stderr,"[*] PPCS loaded. Initialize...\n");
    int r = PPCS_Initialize(initstr);
    fprintf(stderr,"[*] PPCS_Initialize => %d (apiver=%d)\n", r, PPCS_GetAPIVersion?PPCS_GetAPIVersion():-1);

    fprintf(stderr,"[*] PPCS_Connect(did=%s, lan=%d, arg=%d) ...\n", did, lan, carg);
    int h = PPCS_Connect(did, (char)lan, carg);
    fprintf(stderr,"[*] PPCS_Connect => %d\n", h);
    if (h < 0){
        /* try ConnectByServer with common masters if provided */
        const char *srv = getenv("SERVER");
        if (srv && PPCS_ConnectByServer){
            fprintf(stderr,"[*] PPCS_ConnectByServer(server=%s) ...\n", srv);
            h = PPCS_ConnectByServer(did,(char)lan,carg,srv);
            fprintf(stderr,"[*] PPCS_ConnectByServer => %d\n", h);
        }
    }
    if (h < 0){ fprintf(stderr,"[!] connect failed\n"); return 1; }
    fprintf(stderr,"[+] CONNECTED, session handle=%d\n", h);

    if (strcmp(mode,"connect")==0){ sleep(1); PPCS_Close(h); return 0; }

    if (strcmp(mode,"stream")==0){
        const char *pwd = envs("PASSWORD","123456");
        int stream = envi("STREAM",2);
        unsigned char fr[2048]; char js[512]; int fl;
        time_t now=time(NULL); struct tm lt; localtime_r(&now,&lt); long zs=lt.tm_gmtoff, zh=zs/3600;
        snprintf(js,sizeof(js),"{\"pwd\":\"%s\",\"cmd\":\"LoginDev\"}",pwd);
        fl=frame_cmd(js,code,fr,sizeof(fr)); PPCS_Write(h,1,(const char*)fr,fl); usleep(300000);
        snprintf(js,sizeof(js),"{\"state\":3,\"pwd\":\"%s\",\"zone\":%ld,\"zone_s\":%ld,\"time\":%ld,\"cmd\":\"AppointDev\"}",pwd,zh,zs,(long)now);
        fl=frame_cmd(js,code,fr,sizeof(fr)); PPCS_Write(h,1,(const char*)fr,fl); usleep(300000);
        snprintf(js,sizeof(js),"{\"state\":%d,\"pwd\":\"%s\",\"stream\":%d,\"userid\":2,\"cmd\":\"OpenVideo\"}",stream,pwd,stream);
        fl=frame_cmd(js,code,fr,sizeof(fr)); PPCS_Write(h,1,(const char*)fr,fl);
        fprintf(stderr,"[*] streaming H.264 to stdout...\n");
        int tick=0;
        for(;;){
            char b[65536]; int l;
            l=sizeof(b); PPCS_Read(h,0,b,&l,40);
            l=sizeof(b); PPCS_Read(h,1,b,&l,0);
            usleep(40000);
            if(++tick%200==0){   /* ~8s: non-disruptive status poll, like the app */
                snprintf(js,sizeof(js),"{\"cmd\":\"GetDevStream\"}");
                fl=frame_cmd(js,code,fr,sizeof(fr)); PPCS_Write(h,1,(const char*)fr,fl);
                fprintf(stderr,"[*] keepalive; frames=%ld bytes=%ld dropped=%ld gaps=%ld\n",g_vframes,g_vbytes,g_dropped,g_gaps);
            }
        }
    }

    /* ---- probe/diagnostic ---- */
    unsigned char frame[2048];
    char json[512];
    const char *pwd = envs("PASSWORD","123456");
    const char *pwdkey = envs("PWDKEY","pwd");
    int stream = envi("STREAM",0);
    int warm = envi("WARMMS",2000);
    int usepkt = envi("PKT",0);

  if (strcmp(mode,"diag")==0){
    if (PPCS_Check){ unsigned char ss[256]; memset(ss,0,sizeof(ss)); int cr=PPCS_Check(h,ss);
        fprintf(stderr,"[*] Check=%d\n",cr); hexdump(ss,64); }
    usleep(warm*1000);
    time_t now=time(NULL); struct tm lt; localtime_r(&now,&lt);
    long zs=lt.tm_gmtoff; long zh=zs/3600;
    /* replicate app EXACTLY: LoginDev -> AppointDev -> OpenVideo, code=1 */
    snprintf(json,sizeof(json),"{\"pwd\":\"%s\",\"cmd\":\"LoginDev\"}",pwd);
    int fl=frame_cmd(json,code,frame,sizeof(frame));
    int w1=PPCS_Write(h,1,(const char*)frame,fl);
    fprintf(stderr,"[>] LoginDev=%s Write=%d (code=%d)\n",json,w1,code);
    int maxch=envi("MAXCH",4);
    for (int i=0;i<envi("READS",120);i++){
        for (int ch=0;ch<maxch;ch++){
            char b[65536]; int l=sizeof(b);
            int rr=PPCS_Read(h,(char)ch,b,&l,30);
            if (rr>=0&&l>0){ fprintf(stderr,"[<R] ch%d ret=%d len=%d:\n",ch,rr,l); hexdump((unsigned char*)b,l>120?120:l); }
            else if (rr!=-3 && rr!=-11 && i<2) fprintf(stderr,"[.] ch%d ret=%d\n",ch,rr);
        }
        if (i==6){ snprintf(json,sizeof(json),"{\"state\":3,\"pwd\":\"%s\",\"zone\":%ld,\"zone_s\":%ld,\"time\":%ld,\"cmd\":\"AppointDev\"}",pwd,zh,zs,(long)now);
            fl=frame_cmd(json,code,frame,sizeof(frame)); w1=PPCS_Write(h,1,(const char*)frame,fl);
            fprintf(stderr,"[>] AppointDev=%s Write=%d\n",json,w1); }
        if (i==14){ snprintf(json,sizeof(json),"{\"state\":2,\"pwd\":\"%s\",\"stream\":2,\"userid\":2,\"cmd\":\"OpenVideo\"}",pwd);
            fl=frame_cmd(json,code,frame,sizeof(frame)); w1=PPCS_Write(h,1,(const char*)frame,fl);
            fprintf(stderr,"[>] OpenVideo=%s Write=%d\n",json,w1); }
    }
    PPCS_Close(h); return 0;
  }
    if (PPCS_Check){ unsigned char ss[256]; memset(ss,0,sizeof(ss)); int cr=PPCS_Check(h,ss);
        fprintf(stderr,"[*] PPCS_Check after connect => %d, session struct:\n",cr); hexdump(ss,96); }
    fprintf(stderr,"[*] warmup %d ms...\n", warm); usleep(warm*1000);

    snprintf(json,sizeof(json),"{\"%s\":\"%s\",\"cmd\":\"LoginDev\"}", pwdkey, pwd);
    int fl = frame_cmd(json, code, frame, sizeof(frame));
    fprintf(stderr,"[>] LoginDev json=%s (frame %d, code=%d)\n", json, fl, code);
    r = PPCS_Write(h, 1, (const char*)frame, fl);
    fprintf(stderr,"[>] PPCS_Write(ch1 LoginDev) => %d\n", r);

    const char *dump = envs("DUMP","/work/ch3.bin");
    FILE *f = fopen(dump,"wb");
    long ch3total=0; int shown3=0;
    int sent_ov=0;
    int nreads = envi("READS",200);
    for (int i=0;i<nreads;i++){
        /* poll ch0..ch3 with return codes */
        for (int ch=0; ch<=3; ch++){
            char buf[262144]; int len=sizeof(buf);
            int rr = PPCS_Read(h,(char)ch,buf,&len,200);
            if (rr>=0 && len>0){
                if (ch==3){
                    if (f) fwrite(buf,1,len,f);
                    ch3total+=len;
                    if (!shown3){ fprintf(stderr,"[<] ch3 FIRST %d bytes:\n",len); hexdump((unsigned char*)buf,len>160?160:len); shown3=1; }
                } else {
                    fprintf(stderr,"[<] ch%d ret=%d len=%d:\n",ch,rr,len);
                    hexdump((unsigned char*)buf,len>200?200:len);
                }
            } else if (rr<0 && rr!=-3 && i<3 && ch==1){
                fprintf(stderr,"[.] ch%d read ret=%d (non-timeout)\n",ch,rr);
            }
        }
        if (i==3){ /* resend LoginDev */
            PPCS_Write(h,1,(const char*)frame,fl);
            fprintf(stderr,"[>] resent LoginDev\n");
        }
        if (i==6 && !sent_ov){
            const char *ovjson=getenv("OPENVIDEO_JSON");
            if (ovjson) snprintf(json,sizeof(json),"%s",ovjson);
            else snprintf(json,sizeof(json),"{\"state\":1,\"password\":\"%s\",\"stream\":%d,\"userId\":0,\"cmd\":\"OpenVideo\"}",pwd,stream);
            int ol=frame_cmd(json,code,frame,sizeof(frame));
            r=PPCS_Write(h,1,(const char*)frame,ol);
            fprintf(stderr,"[>] OpenVideo json=%s (frame %d) => %d\n",json,ol,r);
            sent_ov=1;
        }
    }
    if (f) fclose(f);
    if (PPCS_Check){ unsigned char ss[256]; memset(ss,0,sizeof(ss)); int cr=PPCS_Check(h,ss);
        fprintf(stderr,"[*] PPCS_Check at end => %d:\n",cr); hexdump(ss,96); }
    fprintf(stderr,"[*] ch3 total bytes=%ld -> %s\n", ch3total, dump);
    PPCS_Close(h);
    return 0;
}
