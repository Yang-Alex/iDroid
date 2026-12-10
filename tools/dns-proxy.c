/* DNS-SD IPC v1 compatibility endpoint for a guest's libsystem_dnssd.
 * Only ordinary A/AAAA name lookup is supported. Answers come from the host's
 * resolver; no addresses or DNS TTLs are invented. Bind below the guest root;
 * ikernel's opt-in IDROID_DNS_PROXY_PATH redirects the fixed iOS client path.
 * Wire reference: Apple's mDNSResponder mDNSShared/dnssd_ipc.h/clientstub.c.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define MAX_PAYLOAD 65536u
#define MAX_CLIENTS 64u
#define MAX_ANSWERS 64u
#define LOOKUP_TIMEOUT_MS 12000
#define DNS_BADPARAM (-65540)
#define DNS_UNSUPPORTED (-65544)
#define DNS_NORECORD (-65554)
#define DNS_SERVICE_NOT_RUNNING (-65563)
extern char **environ;
static char self_path[4096];
static atomic_uint client_count;
static int trace_enabled(void) { const char *v=getenv("IDROID_DNS_TRACE");return v&&!strcmp(v,"1"); }
struct address { int32_t family; uint8_t bytes[16]; };
struct lookup { int32_t error; uint32_t count; struct address addresses[MAX_ANSWERS]; };
static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000; }
static uint16_t be16(const void *p) { uint16_t v; memcpy(&v,p,2); return ntohs(v); }
static uint32_t be32(const void *p) { uint32_t v; memcpy(&v,p,4); return ntohl(v); }
static void put16(void *p,uint16_t v) { v=htons(v); memcpy(p,&v,2); }
static void put32(void *p,uint32_t v) { v=htonl(v); memcpy(p,&v,4); }
static int write_all(int fd,const void *buffer,size_t n) {
 const uint8_t *p=buffer;
 while(n) { ssize_t r=write(fd,p,n); if(r<0&&errno==EINTR)continue; if(r<=0)return -1; p+=r;n-=(size_t)r; }
 return 0;
}
/* Collect SCM_RIGHTS even when it accompanies the last data byte, as libdns_sd
 * does for a request shared on an existing connection. Surplus rights are closed. */
static int receive_exact(int fd,uint8_t *buffer,size_t size,int *ackfd,int64_t deadline) {
 while(size) {
  int64_t left=deadline-now_ms(); if(left<=0)return -1;
  struct pollfd p={fd,POLLIN,0}; int r;
  do r=poll(&p,1,(int)left);while(r<0&&errno==EINTR);
  if(r<=0)return -1;
  char control[CMSG_SPACE(16*sizeof(int))];
  struct iovec iov={buffer,size}; struct msghdr msg={0};
  msg.msg_iov=&iov;msg.msg_iovlen=1;msg.msg_control=control;msg.msg_controllen=sizeof control;
  ssize_t n=recvmsg(fd,&msg,0); if(n<0&&errno==EINTR)continue; if(n<=0)return -1;
  int extra=0;
  for(struct cmsghdr *c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)) {
   if(c->cmsg_level!=SOL_SOCKET||c->cmsg_type!=SCM_RIGHTS)continue;
   if(c->cmsg_len<CMSG_LEN(0)){extra=1;break;}
   size_t count=(c->cmsg_len-CMSG_LEN(0))/sizeof(int); int *fds=(int*)CMSG_DATA(c);
   for(size_t i=0;i<count;i++) { if(*ackfd<0){fcntl(fds[i],F_SETFD,FD_CLOEXEC);*ackfd=fds[i];}else{close(fds[i]);extra=1;} }
  }
  if((msg.msg_flags&MSG_CTRUNC)||extra)return -1;
  buffer+=n;size-=(size_t)n;
 }
 return 0;
}
static int peer_is_ours(int fd) {
#ifdef __linux__
 struct ucred credential; socklen_t size=sizeof credential;
 return !getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&credential,&size)&&credential.uid==getuid();
#else
 uid_t uid;gid_t gid;return !getpeereid(fd,&uid,&gid)&&uid==getuid();
#endif
}
static int lookup_child(const char *host,int family) {
 struct lookup result={0};struct addrinfo hints={0},*answers=NULL;
 hints.ai_family=family;hints.ai_socktype=SOCK_STREAM;
 result.error=getaddrinfo(host,NULL,&hints,&answers);
 for(struct addrinfo *p=answers;p&&result.count<MAX_ANSWERS;p=p->ai_next) {
  struct address a={0};a.family=p->ai_family;
  if(a.family==AF_INET&&p->ai_addrlen>=sizeof(struct sockaddr_in))memcpy(a.bytes,&((struct sockaddr_in*)p->ai_addr)->sin_addr,4);
  else if(a.family==AF_INET6&&p->ai_addrlen>=sizeof(struct sockaddr_in6))memcpy(a.bytes,&((struct sockaddr_in6*)p->ai_addr)->sin6_addr,16);
  else continue;
  int duplicate=0;for(unsigned i=0;i<result.count;i++)if(!memcmp(&a,&result.addresses[i],sizeof a))duplicate=1;
  if(!duplicate)result.addresses[result.count++]=a;
 }
 if(answers)freeaddrinfo(answers);
 return write_all(STDOUT_FILENO,&result,sizeof result)?1:0;
}
/* A subprocess puts an absolute bound on libc/netd resolver time. Killing a
 * stalled lookup cannot leave a cancelled resolver thread holding libc locks. */
static int lookup_host(const char *host,int family,struct lookup *result) {
 int fds[2];if(pipe(fds))return -1;
 fcntl(fds[0],F_SETFD,FD_CLOEXEC);fcntl(fds[1],F_SETFD,FD_CLOEXEC);
 posix_spawn_file_actions_t actions;posix_spawn_file_actions_init(&actions);
 posix_spawn_file_actions_adddup2(&actions,fds[1],STDOUT_FILENO);
 posix_spawn_file_actions_addclose(&actions,fds[0]);
 posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
 posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0);
 char number[16];snprintf(number,sizeof number,"%d",family);
 char *args[]={self_path,"--lookup",(char*)host,number,NULL};pid_t child;
 int error=posix_spawn(&child,self_path,&actions,NULL,args,environ);
 posix_spawn_file_actions_destroy(&actions);close(fds[1]);
 if(error){close(fds[0]);errno=error;if(trace_enabled())fprintf(stderr,"dns-proxy: lookup spawn failed errno=%d\n",error);return -1;}
 size_t have=0;int64_t deadline=now_ms()+LOOKUP_TIMEOUT_MS;
 while(have<sizeof *result) {
  int64_t left=deadline-now_ms();if(left<=0)break;
  struct pollfd p={fds[0],POLLIN,0};int r=poll(&p,1,(int)left);
  if(r<0&&errno==EINTR)continue;if(r<=0)break;
  ssize_t n=read(fds[0],(uint8_t*)result+have,sizeof *result-have);
  if(n<0&&errno==EINTR)continue;if(n<=0)break;have+=(size_t)n;
 }
 close(fds[0]);if(have!=sizeof *result)kill(child,SIGKILL);
 int status=-1;while(waitpid(child,&status,0)<0&&errno==EINTR){}
 if(trace_enabled())fprintf(stderr,"dns-proxy: lookup family=%d bytes=%zu child_status=%d eai=%d count=%u\n",family,have,status,have==sizeof *result?result->error:0,have==sizeof *result?result->count:0);
 if(have!=sizeof *result||result->count>MAX_ANSWERS)return -1;
 return 0;
}
static int acknowledge(int socket,int *ackfd,int32_t error,int noerrsd) {
 if(noerrsd){if(*ackfd>=0){close(*ackfd);*ackfd=-1;}return 0;}
 uint32_t wire=htonl((uint32_t)error);int result=write_all(*ackfd>=0?*ackfd:socket,&wire,4);
 if(*ackfd>=0){close(*ackfd);*ackfd=-1;}return result;
}
static int reply(int fd,const uint8_t context[8],uint32_t operation,uint32_t flags,
                 int32_t error,const char *name,uint16_t type,const uint8_t *data,uint16_t length) {
 size_t namesize=strlen(name)+1,payload=12+namesize+6+length+4;
 uint8_t *b=calloc(1,28+payload);if(!b)return -1;
 put32(b,1);put32(b+4,(uint32_t)payload);put32(b+12,operation);memcpy(b+16,context,8);
 put32(b+28,flags);put32(b+32,0);put32(b+36,(uint32_t)error);
 size_t at=40;memcpy(b+at,name,namesize);at+=namesize;
 put16(b+at,type);put16(b+at+2,1);put16(b+at+4,length);at+=6;
 if(length)memcpy(b+at,data,length);at+=length;put32(b+at,0); // Unknown TTL: do not cache it.
 int r=write_all(fd,b,28+payload);free(b);return r;
}
static int respond_lookup(int fd,const uint8_t context[8],uint32_t operation,
                          const char *name,unsigned protocol) {
 struct lookup result={0};int family=protocol==1?AF_INET:protocol==2?AF_INET6:AF_UNSPEC;
 if(lookup_host(name,family,&result))result.error=EAI_AGAIN;
 unsigned v4=0,v6=0;for(unsigned i=0;i<result.count;i++){v4+=result.addresses[i].family==AF_INET;v6+=result.addresses[i].family==AF_INET6;}
 unsigned remaining=result.count+((protocol&1)&&!v4)+((protocol&2)&&!v6);
 for(unsigned i=0;i<result.count;i++) {
  const struct address *a=&result.addresses[i];uint16_t type=a->family==AF_INET?1:28,size=a->family==AF_INET?4:16;
  unsigned flags=2u|(--remaining?1u:0u);if(reply(fd,context,operation,flags,0,name,type,a->bytes,size))return -1;
 }
 for(unsigned family_bit=1;family_bit<=2;family_bit*=2)if((protocol&family_bit)&&!(family_bit==1?v4:v6)) {
  int32_t error=result.error==EAI_AGAIN?DNS_SERVICE_NOT_RUNNING:DNS_NORECORD;
  if(reply(fd,context,operation,--remaining?1:0,error,name,family_bit==1?1:28,NULL,0))return -1;
 }
 return 0;
}
static void *connection(void *argument) {
 int fd=(int)(intptr_t)argument, shared=0;
 struct timeval timeout={5,0};setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof timeout);
 while(1) {
  struct pollfd waiting={fd,POLLIN,0};int available;
  do available=poll(&waiting,1,-1);while(available<0&&errno==EINTR);
  if(available<=0)break;
  uint8_t header[28];int ackfd=-1;int64_t deadline=now_ms()+5000;
  if(receive_exact(fd,header,sizeof header,&ackfd,deadline)) {if(ackfd>=0)close(ackfd);break;}
  uint32_t version=be32(header),size=be32(header+4),ipcflags=be32(header+8),op=be32(header+12);
  if(trace_enabled())fprintf(stderr,"dns-proxy: request version=%u operation=%u flags=%#x bytes=%u shared=%d\n",version,op,ipcflags,size,shared);
  if(version!=1||size>MAX_PAYLOAD){if(ackfd>=0)close(ackfd);break;}
  uint8_t *payload=malloc(size?size:1);if(!payload){if(ackfd>=0)close(ackfd);break;}
  if(receive_exact(fd,payload,size,&ackfd,deadline)){free(payload);if(ackfd>=0)close(ackfd);break;}
  if(op==63){free(payload);if(ackfd>=0)close(ackfd);continue;}
  if(ackfd>=0) {
   int type=0;socklen_t type_length=sizeof type;
   if(getsockopt(ackfd,SOL_SOCKET,SO_TYPE,&type,&type_length)||type!=SOCK_STREAM||!peer_is_ours(ackfd)) {
    close(ackfd);free(payload);break;
   }
  }
  size_t start=0;int32_t error=0;unsigned protocol=0;const char *name=NULL;
  if(shared&&op!=1&&op!=19){if(!size||payload[0])error=DNS_UNSUPPORTED;else start=1;}
  if(!error&&(op==15||op==8)) {
   size_t prefix=op==15?12:8;
   if(size<start+prefix+1)error=DNS_BADPARAM;
   else {
    uint32_t interface=be32(payload+start+4);
    protocol=op==15?be32(payload+start+8):0;
    name=(const char*)payload+start+prefix;
    const char *end=memchr(name,0,size-start-prefix);
    if(!end||end==name||(size_t)(end-name)>1024)error=DNS_BADPARAM;
    else if(interface&&interface!=2)error=DNS_UNSUPPORTED;
    else if(op==15){if(protocol&~3u)error=DNS_UNSUPPORTED;else if(!protocol)protocol=3;}
    else {
     size_t at=(size_t)(end-(char*)payload)+1;
     if(size<at+4)error=DNS_BADPARAM;
     else {uint16_t type=be16(payload+at),rrclass=be16(payload+at+2);if(rrclass!=1||(type!=1&&type!=28))error=DNS_UNSUPPORTED;else protocol=type==1?1:2;}
    }
   }
  } else if(op!=1&&op!=19)error=DNS_UNSUPPORTED;
  if(acknowledge(fd,&ackfd,error,!!(ipcflags&4))){free(payload);break;}
  if(error&&(ipcflags&4)) {
   uint8_t async[40]={0};put32(async,1);put32(async+4,12);put32(async+12,73);
   memcpy(async+16,header+16,12);put32(async+36,(uint32_t)error);
   if(write_all(fd,async,sizeof async)){free(payload);break;}
  }
  if(!error&&(op==1||op==19))shared=1;
  if(!error&&(op==15||op==8)&&!(ipcflags&1)) {
   if(respond_lookup(fd,header+16,op==15?72:68,name,protocol)){free(payload);break;}
  }
  free(payload);
 }
 close(fd);atomic_fetch_sub(&client_count,1);return NULL;
}
int main(int argc,char **argv) {
 signal(SIGPIPE,SIG_IGN);
 if(argc==4&&!strcmp(argv[1],"--lookup"))return lookup_child(argv[2],atoi(argv[3]));
 if(argc!=2){fprintf(stderr,"Usage: dns-proxy APP_PRIVATE_UNIX_SOCKET\n");return 2;}
 if(!realpath(argv[0],self_path)){perror("dns-proxy: resolve executable");return 1;}
 if(strlen(argv[1])>=sizeof(((struct sockaddr_un*)0)->sun_path)){fprintf(stderr,"dns-proxy: socket path too long\n");return 2;}
 int fd=socket(AF_UNIX,SOCK_STREAM,0);if(fd<0){perror("dns-proxy: socket");return 1;}
 fcntl(fd,F_SETFD,FD_CLOEXEC);
 struct sockaddr_un address={0};address.sun_family=AF_UNIX;strcpy(address.sun_path,argv[1]);
 if(bind(fd,(struct sockaddr*)&address,sizeof address)) {
  // Only a stale same-owner socket may be replaced, never a file or a live endpoint.
  struct stat st;int probe=socket(AF_UNIX,SOCK_STREAM,0);int live=connect(probe,(struct sockaddr*)&address,sizeof address)==0;int reason=errno;close(probe);
  if(live||reason!=ECONNREFUSED||lstat(argv[1],&st)||!S_ISSOCK(st.st_mode)||st.st_uid!=getuid()||unlink(argv[1])||bind(fd,(struct sockaddr*)&address,sizeof address)){
   fprintf(stderr,"dns-proxy: cannot bind private endpoint\n");close(fd);return 1;
  }
 }
 if(chmod(argv[1],0600)||listen(fd,16)){perror("dns-proxy: listen");close(fd);return 1;}
 fprintf(stderr,"dns-proxy: listening on %s\n",argv[1]);fflush(stderr);
 while(1) {
  int client=accept(fd,NULL,NULL);if(client<0){if(errno==EINTR)continue;break;}
  fcntl(client,F_SETFD,FD_CLOEXEC);
  if(!peer_is_ours(client)||atomic_fetch_add(&client_count,1)>=MAX_CLIENTS){if(peer_is_ours(client))atomic_fetch_sub(&client_count,1);close(client);continue;}
  pthread_t thread;pthread_attr_t attributes;pthread_attr_init(&attributes);pthread_attr_setstacksize(&attributes,256*1024);
  int r=pthread_create(&thread,&attributes,connection,(void*)(intptr_t)client);pthread_attr_destroy(&attributes);
  if(r){atomic_fetch_sub(&client_count,1);close(client);}else pthread_detach(thread);
 }
 close(fd);return 1;
}
