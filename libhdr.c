#define _DARWIN_C_SOURCE
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
#define S static
#define C const
#define Z size_t
#define R ssize_t
#define P(x) pthread_##x
#define L(m) P(mutex_lock)(&m)
#define U(m) P(mutex_unlock)(&m)
#define A(...) __attribute__((__VA_ARGS__))
#define FA(x,...) posix_spawn_file_actions_##x(&fa,##__VA_ARGS__)
#define W(a,b) if(wa(f,a,b))return-1
#define N(x) strncmp(s,x,sizeof(x)-1)
#define F fcntl
#define M memchr
#define WP(x) waitpid(pid,&ws,x)
#define MI PTHREAD_MUTEX_INITIALIZER
#define SL usleep(5000),tk--
typedef unsigned char u8;typedef struct iovec V;typedef C char*CS;typedef C u8 CU;
S P(mutex_t)fm=MI,cm=MI;S P(cond_t)cv=PTHREAD_COND_INITIALIZER;
S P(t)th;S pid_t tp;S int ty,sp,nf,hp,lf=1;S u8 st,hl,ov,*py,*pd,fc[1024];S Z pl,pc,pn;S CU H[]="\x1b]52;";
S CS ev(CS a,CS b,CS d){CS v=getenv(a);return v&&*v?v:(v=getenv(b))&&*v?v:d;}
S int it(int f){return ty&&f>0&&(f>=1024?isatty(f):(fc[f]?:(fc[f]=isatty(f)?2:1))==2);}
S int wa(int f,C void*p,Z n){for(CU*s=p;n;){R w=write(f,s,n);if(w>0)s+=w,n-=w;else if(errno!=EINTR)return 1;}return 0;}
S void pb(u8*d,Z n){
CS bn=ev("HDR_PBCOPY","RODEO_MAC_PBCOPY","/usr/bin/pbcopy"),dg=ev("HDR_DEBUG","RODEO_MAC_DEBUG",0),lg=getenv("LANG");
int p[2],to=0,ws=0,tk=400;char**e=*_NSGetEnviron(),*s;Z of=0,ec=0,k=0;
if(pipe(p))return;
F(p[0],F_SETFD,1);F(p[1],F_SETFD,1);F(p[1],F_SETFL,O_NONBLOCK);F(p[1],F_SETNOSIGPIPE,1);
posix_spawn_file_actions_t fa;FA(init);FA(adddup2,p[0],0);FA(addopen,1,"/dev/null",1,0);FA(adddup2,1,2);
while(e[ec])ec++;char**ne=malloc(ec*8+24);
while((s=*e++))if(N("LC_ALL=")&&N("LC_CTYPE=")&&N("DYLD_INSERT_LIBRARIES="))ne[k++]=s;
if(!lg||!*lg)ne[k++]="LANG=en_US.UTF-8";ne[k++]="LC_CTYPE=UTF-8";ne[k]=0;
pid_t pid=0;int sr=posix_spawnp(&pid,bn,&fa,0,(char*[]){(char*)bn,0},ne);FA(destroy);free(ne);close(p[0]);
if(!sr){
while(of<n&&tk){R w=write(p[1],d+of,n-of);if(w>0)of+=w;else if(errno==EAGAIN)SL;else if(errno!=EINTR)break;}
close(p[1]);while(tk&&!WP(WNOHANG))SL;
if(!tk&&!WP(WNOHANG))kill(pid,9),to=1,WP(0);
}else close(p[1]);
int b=sr||to||ws;nf+=b;
if(dg){int f=open(dg,O_CREAT|O_APPEND|O_WRONLY,0600);if(f>=0)dprintf(f,"%ld status=%s bytes=%zu\n",time(0),to?"timeout":b?"failed":"ok",n),close(f);}
}
S void*cb(void*a){(void)a;for(;;){L(cm);while(!hp&&!sp)P(cond_wait)(&cv,&cm);if(!hp&&sp)return U(cm),(void*)0;u8*d=pd;Z n=pn;pd=0;pn=hp=0;U(cm);pb(d,n);free(d);}}
S void od(void){
u8*s=ov?0:M(py,';',pl),*r=s+1,*p=r,*e=py+pl,*q=r;pl=ov=0;if(!s)return;
while(p<e&&*p<=' ')p++;if(p==e)return;
unsigned ac=0;int b=0;
for(;p<e;p++)if(*p>' '&&*p!='='){int c=*p,v=c>64&&c<91?c-65:c>96&&c<123?c-71:c>47&&c<58?c+4:c==43?62:c==47?63:-1;if(v<0)return;ac=ac<<6|v;b+=6;if(b>=8)*q++=ac>>(b-=8);}
Z o=q-r;u8*cp=b==6?0:malloc(o?:1);if(!cp)return;memcpy(cp,r,o);
L(cm);free(pd);pd=cp;pn=o;hp=1;if(tp!=getpid()&&!P(create)(&th,0,cb,0))sp=0,tp=getpid();P(cond_signal)(&cv);U(cm);
}
S int cl(CU*b,Z n){if(!n)return 1;for(CU*p=b,*e=b+n,*x;(x=M(p,27,e-p));p=x+1)if(x+1==e||x[1]==']')return 0;return 1;}
S int fd(int f,CU*b,Z n){lf=f;for(Z i=0;i<n;){u8 c=b[i],t[2]={27,c};CU*s=b+i;Z r=n-i;
if(!st){CU*x=M(s,27,r);Z k=x?(Z)(x-s):r;W(s,k);if(!x)return 0;st=1;i+=k+1;}
else if(st<2){i++;if(c==']')hl=0,st=2;else if(c==27){W(H,1);}else{W(t,2);st=0;}}
else if(st<3){i++;if(c==H[2+hl]){if(++hl==3)pl=ov=0,st=3;}else{W(H,2+hl);if(c==27)st=1;else{W(&c,1);st=0;}}}
else if(st<4){CU*bl=M(s,7,r),*es=M(s,27,r),*ct=bl&&(!es||bl<es)?bl:es?:b+n;Z k=ct-s,nk=pl+k;
if(!ov&&k){if(nk>1<<22||((nk>pc)&&!(py=realloc(py,pc=nk*2))))pl=0,ov=1;else memcpy(py+pl,s,k),pl=nk;}
i=ct-b+(ct<b+n);if(ct==bl)od(),st=0;else if(ct==es)st=4;}
else{i++;if(c=='\\')od(),st=0;else{pl=ov=0;if(c==27)st=1;else{W(t,2);st=0;}}}
}return 0;}
int h_close(int f){if((unsigned)f<1024)fc[f]=0;return close(f);}
R h_write(int f,C void*b,Z n){if(!n||!it(f))return write(f,b,n);L(fm);if(!st&&cl(b,n))return U(fm),write(f,b,n);int r=fd(f,b,n);return U(fm),r?-1:(R)n;}
R h_writev(int f,C V*v,int c){if(c<=0||!it(f))return writev(f,v,c);L(fm);C V*q=v,*e=v+c;if(!st){while(q<e&&cl(q->iov_base,q->iov_len))q++;if(q==e)return U(fm),writev(f,v,c);}R t=0;for(q=v;q<e;t+=q++->iov_len)if(fd(f,q->iov_base,q->iov_len))return U(fm),-1;return U(fm),t;}
A(constructor)S void hi(void){ty=isatty(1)?(fc[1]=2):isatty(0);}
A(destructor)S void hf(void){if(ty){L(fm);if(st&&st<3)wa(lf,H,st<2?1:2+hl);st=ty=0;U(fm);}if(tp==getpid()){L(cm);sp=1;P(cond_signal)(&cv);U(cm);P(join)(th,0);if(nf)dprintf(2,"hdr: fail %d\n",nf);}}
#define IP(f) A(used,section("__DATA,__interpose"))S C void*_i_##f[2]={(void*)(long)h_##f,(void*)(long)f};
IP(write) IP(writev) IP(close)
