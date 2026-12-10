// Transport ABI tests use real kernel loopback sockets, not an external service.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s errno=%d\n", __LINE__, #c, errno); ++bad; } } while(0)
static int ready(int fd, short events) { struct pollfd p={fd,events,0}; return poll(&p,1,2000)>0; }
static void tcp(int family) {
  int server=socket(family,SOCK_STREAM,0); CHECK(server>=0); if(server<0)return;
  struct sockaddr_storage addr={0}; socklen_t size;
  if(family==AF_INET){struct sockaddr_in *a=(void*)&addr;a->sin_len=sizeof(*a);a->sin_family=family;a->sin_addr.s_addr=htonl(INADDR_LOOPBACK);size=sizeof(*a);}
  else{struct sockaddr_in6 *a=(void*)&addr;a->sin6_len=sizeof(*a);a->sin6_family=family;a->sin6_addr=in6addr_loopback;size=sizeof(*a);}
  CHECK(bind(server,(void*)&addr,size)==0);CHECK(listen(server,2)==0);
  socklen_t n=sizeof(addr); CHECK(getsockname(server,(void*)&addr,&n)==0);CHECK(n==size);CHECK(((struct sockaddr*)&addr)->sa_family==family);
  int client=socket(family,SOCK_STREAM,0);CHECK(client>=0); if(client<0){close(server);return;}
  CHECK(fcntl(client,F_SETFL,O_NONBLOCK)==0);
  int r=connect(client,(void*)&addr,size);CHECK(r==0 || (r<0&&errno==EINPROGRESS));
  CHECK(ready(client,POLLOUT));int e=-1;n=sizeof(e);CHECK(getsockopt(client,SOL_SOCKET,SO_ERROR,&e,&n)==0);CHECK(e==0&&n==4);
  CHECK(ready(server,POLLIN));int accepted=accept(server,NULL,NULL);CHECK(accepted>=0);
  if(accepted>=0){
    const char a[]="transport-",b[]="abi";struct iovec vectors[]={{(void*)a,sizeof(a)-1},{(void*)b,sizeof(b)}};
    struct msghdr sent={0};sent.msg_iov=vectors;sent.msg_iovlen=2;CHECK(sendmsg(client,&sent,0)==(ssize_t)(sizeof(a)+sizeof(b)-1));
    char data[64]={0};CHECK(ready(accepted,POLLIN));CHECK(recv(accepted,data,sizeof(data),0)==(ssize_t)(sizeof(a)+sizeof(b)-1));CHECK(!strcmp(data,"transport-abi"));
    struct sockaddr_storage peer={0};n=sizeof(peer);CHECK(getpeername(accepted,(void*)&peer,&n)==0);CHECK(((struct sockaddr*)&peer)->sa_family==family);
    unsigned char truncated[32];memset(truncated,0xA7,sizeof(truncated));n=1;CHECK(getsockname(accepted,(void*)truncated,&n)==0);CHECK(n==size);CHECK(truncated[0]==size&&truncated[1]==0xA7);
    CHECK(shutdown(client,SHUT_WR)==0);CHECK(ready(accepted,POLLIN));CHECK(recv(accepted,data,sizeof(data),0)==0);
    close(accepted);
  }
  close(client);close(server);printf("TCP family %d complete\n",family);
}
static void udp(void) {
 int fd=socket(AF_INET,SOCK_DGRAM,0);CHECK(fd>=0);if(fd<0)return;
 struct sockaddr_in sa={0};sa.sin_len=sizeof(sa);sa.sin_family=AF_INET;sa.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 CHECK(bind(fd,(void*)&sa,sizeof(sa))==0);socklen_t n=sizeof(sa);CHECK(getsockname(fd,(void*)&sa,&n)==0);
 CHECK(sendto(fd,"abcdef",6,0,(void*)&sa,sizeof(sa))==6);CHECK(ready(fd,POLLIN));char data[8]={0};struct sockaddr_in from={0};n=sizeof(from);
 CHECK(recvfrom(fd,data,sizeof(data),MSG_PEEK,(void*)&from,&n)==6);CHECK(!memcmp(data,"abcdef",6));CHECK(from.sin_family==AF_INET&&n==sizeof(from));
 char tiny[3];struct iovec iov={tiny,sizeof(tiny)};struct msghdr received={0};received.msg_iov=&iov;received.msg_iovlen=1;
 CHECK(recvmsg(fd,&received,0)==3);CHECK((received.msg_flags&MSG_TRUNC)!=0);CHECK(!memcmp(tiny,"abc",3));
 errno=0;CHECK(recv(fd,data,sizeof(data),MSG_DONTWAIT)==-1&&errno==EAGAIN);
 struct timeval timeout={1,234000},got={0};CHECK(setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout))==0);n=sizeof(got);CHECK(getsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&got,&n)==0);CHECK(n==sizeof(got)&&got.tv_sec==1&&got.tv_usec>=234000);
 close(fd);puts("UDP addresses/peek/truncation/nonblocking/timeout complete");
}
static void rights(void) {
 int pair[2],pipefd[2];CHECK(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);CHECK(pipe(pipefd)==0);
 char sentbyte='x';struct iovec iov={&sentbyte,1};unsigned char control[CMSG_SPACE(sizeof(int))]={0};struct msghdr sent={0};sent.msg_iov=&iov;sent.msg_iovlen=1;sent.msg_control=control;sent.msg_controllen=sizeof(control);
 struct cmsghdr *h=CMSG_FIRSTHDR(&sent);h->cmsg_len=CMSG_LEN(sizeof(int));h->cmsg_level=SOL_SOCKET;h->cmsg_type=SCM_RIGHTS;memcpy(CMSG_DATA(h),&pipefd[0],sizeof(int));
 CHECK(sendmsg(pair[0],&sent,0)==1);char gotbyte=0;struct iovec outiov={&gotbyte,1};unsigned char outcontrol[128]={0};struct msghdr received={0};received.msg_iov=&outiov;received.msg_iovlen=1;received.msg_control=outcontrol;received.msg_controllen=sizeof(outcontrol);
 CHECK(ready(pair[1],POLLIN));CHECK(recvmsg(pair[1],&received,0)==1);CHECK(gotbyte=='x');h=CMSG_FIRSTHDR(&received);CHECK(h&&h->cmsg_level==SOL_SOCKET&&h->cmsg_type==SCM_RIGHTS&&h->cmsg_len==CMSG_LEN(sizeof(int)));
 if(h){int passed=-1;memcpy(&passed,CMSG_DATA(h),4);CHECK(write(pipefd[1],"ok",2)==2);char text[2];CHECK(read(passed,text,2)==2&&!memcmp(text,"ok",2));close(passed);}
 close(pair[0]);close(pair[1]);close(pipefd[0]);close(pipefd[1]);puts("SCM_RIGHTS ABI complete");
}
static void initial_data(void) {
 int server=socket(AF_INET,SOCK_STREAM,0);CHECK(server>=0);struct sockaddr_in sa={0};sa.sin_len=sizeof(sa);sa.sin_family=AF_INET;sa.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 CHECK(bind(server,(void*)&sa,sizeof(sa))==0);CHECK(listen(server,2)==0);socklen_t len=sizeof(sa);CHECK(getsockname(server,(void*)&sa,&len)==0);
 int client=socket(AF_INET,SOCK_STREAM,0);sa_endpoints_t endpoints={0};endpoints.sae_dstaddr=(void*)&sa;endpoints.sae_dstaddrlen=sizeof(sa);struct iovec iov={(void*)"initial",7};size_t sent=0;sae_connid_t id=0;
 CHECK(connectx(client,&endpoints,SAE_ASSOCID_ANY,0,&iov,1,&sent,&id)==0);CHECK(sent==7);
 CHECK(ready(server,POLLIN));int peer=accept(server,NULL,NULL);CHECK(peer>=0);if(peer>=0){char data[8]={0};CHECK(ready(peer,POLLIN));CHECK(recv(peer,data,sizeof(data),0)==7&&!strcmp(data,"initial"));close(peer);}
 close(client);close(server);puts("connectx initial data complete");
}
int main(void){setbuf(stdout,NULL);tcp(AF_INET);tcp(AF_INET6);udp();rights();initial_data();printf("failures=%d\n",bad);if(!bad)puts("done");return bad?1:0;}
