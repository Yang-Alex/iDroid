// Real loopback EVFILT_SOCK plus shared-fd READ/WRITE regression. No external network.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef EVFILT_SOCK
#define EVFILT_SOCK (-13)
#endif
#define SOCK_CONNECTED 0x800u
#define SOCK_DISCONNECTED 0x1000u
#define SOCK_READCLOSED 0x2u
#define SOCK_WRITECLOSED 0x4u
#define SOCK_NOTES (SOCK_CONNECTED | SOCK_DISCONNECTED | SOCK_READCLOSED | SOCK_WRITECLOSED)
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s errno=%d\n",__LINE__,#c,errno); ++failures; } } while(0)
static int ready(int fd, short events) { struct pollfd p={fd,events,0};return poll(&p,1,2000)>0; }
static int change(int kq,int fd,int filter,unsigned flags,unsigned notes,uintptr_t tag) {
  struct kevent input,output;struct timespec zero={0};
  EV_SET(&input,fd,filter,flags|EV_RECEIPT,notes,0,(void*)tag);
  int n=kevent(kq,&input,1,&output,1,&zero);
  if(n!=1 || !(output.flags&EV_ERROR)) { CHECK(0); return -1; }
  return (int)output.data;
}
static int wait_event(int kq,int filter,unsigned notes,uintptr_t tag,struct kevent *result) {
  for(int turn=0;turn<15;++turn) {
    struct kevent events[16];struct timespec timeout={0,200000000};
    int n=kevent(kq,NULL,0,events,16,&timeout);
    if(n<0){CHECK(0);return 0;}
    for(int i=0;i<n;++i) {
      printf("event fd=%lu filter=%d flags=%#x notes=%#x data=%ld tag=%lu\n",
             (unsigned long)events[i].ident,events[i].filter,events[i].flags,events[i].fflags,
             (long)events[i].data,(unsigned long)events[i].udata);
      if(events[i].filter==filter && (!notes || (events[i].fflags&notes)) &&
         (!tag || (uintptr_t)events[i].udata==tag)) {*result=events[i];return 1;}
    }
  }
  return 0;
}
static int quiet(int kq) {
  struct kevent events[16];struct timespec timeout={0,120000000};
  return kevent(kq,NULL,0,events,16,&timeout)==0;
}
static int listener(struct sockaddr_in *address,int listen_now) {
  int fd=socket(AF_INET,SOCK_STREAM,0);CHECK(fd>=0);if(fd<0)return -1;
  memset(address,0,sizeof(*address));address->sin_len=sizeof(*address);address->sin_family=AF_INET;
  address->sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  CHECK(bind(fd,(void*)address,sizeof(*address))==0);
  socklen_t size=sizeof(*address);CHECK(getsockname(fd,(void*)address,&size)==0);
  if(listen_now) CHECK(listen(fd,4)==0);
  return fd;
}
static int connect_to(struct sockaddr_in *address) {
  int fd=socket(AF_INET,SOCK_STREAM,0);CHECK(fd>=0);if(fd<0)return -1;
  CHECK(fcntl(fd,F_SETFL,O_NONBLOCK)==0);
  int r=connect(fd,(void*)address,sizeof(*address));CHECK(r==0 || (r==-1&&errno==EINPROGRESS));
  CHECK(ready(fd,POLLOUT));return fd;
}
static void multiplex(void) {
  struct sockaddr_in address;int server=listener(&address,1),client=connect_to(&address);
  if(server<0||client<0)return;
  CHECK(ready(server,POLLIN));int peer=accept(server,NULL,NULL);CHECK(peer>=0);if(peer<0)return;
  int q1=kqueue(),q2=kqueue();CHECK(q1>=0&&q2>=0);struct kevent event;
  CHECK(change(q1,client,EVFILT_READ,EV_ADD|EV_DISPATCH,0,11)==0);
  CHECK(change(q2,client,EVFILT_WRITE,EV_ADD|EV_DISPATCH,0,22)==0);
  CHECK(change(q1,client,EVFILT_SOCK,EV_ADD|EV_CLEAR|EV_DISPATCH,SOCK_NOTES,33)==0);
  int got=wait_event(q1,EVFILT_SOCK,SOCK_CONNECTED,33,&event);CHECK(got);
  if(got)CHECK(!(event.fflags&(SOCK_DISCONNECTED|SOCK_READCLOSED|SOCK_WRITECLOSED))&&(event.data&1));
  CHECK(wait_event(q2,EVFILT_WRITE,0,22,&event));
  CHECK(write(peer,"a",1)==1);got=wait_event(q1,EVFILT_READ,0,11,&event);CHECK(got);
  char bytes[4];if(got)CHECK(read(client,bytes,1)==1&&bytes[0]=='a');
  CHECK(change(q2,client,EVFILT_WRITE,EV_ENABLE,0,22)==0);
  CHECK(wait_event(q2,EVFILT_WRITE,0,22,&event));
  CHECK(change(q2,client,EVFILT_WRITE,EV_DELETE,0,22)==0);
  CHECK(change(q1,client,EVFILT_READ,EV_ENABLE,0,11)==0);
  CHECK(write(peer,"b",1)==1);got=wait_event(q1,EVFILT_READ,0,11,&event);CHECK(got);
  if(got)CHECK(read(client,bytes,1)==1&&bytes[0]=='b');
  CHECK(shutdown(peer,SHUT_WR)==0);CHECK(quiet(q1)); // SOCK and READ are dispatch-disabled.
  CHECK(change(q1,client,EVFILT_SOCK,EV_ENABLE,0,33)==0);
  got=wait_event(q1,EVFILT_SOCK,SOCK_READCLOSED,33,&event);CHECK(got);
  if(got)CHECK(!(event.fflags&SOCK_CONNECTED)); // Already delivered level note is not replayed.
  // Both filters share one host epoll sample: RDHUP must not contaminate WRITE.
  CHECK(change(q1,client,EVFILT_READ,EV_ENABLE,0,11)==0);
  CHECK(change(q2,client,EVFILT_WRITE,EV_ADD|EV_DISPATCH,0,23)==0);
  got=wait_event(q1,EVFILT_READ,0,11,&event);CHECK(got);
  if(got)CHECK(event.flags&EV_EOF);
  got=wait_event(q2,EVFILT_WRITE,0,23,&event);CHECK(got);
  if(got)CHECK(!(event.flags&EV_EOF));
  CHECK(write(client,"w",1)==1);CHECK(ready(peer,POLLIN));
  CHECK(read(peer,bytes,1)==1&&bytes[0]=='w');
  CHECK(change(q2,client,EVFILT_WRITE,EV_DELETE,0,23)==0);
  CHECK(shutdown(client,SHUT_WR)==0);
  CHECK(change(q1,client,EVFILT_SOCK,EV_ENABLE,0,33)==0);
  CHECK(wait_event(q1,EVFILT_SOCK,SOCK_WRITECLOSED,33,&event));
  CHECK(change(q1,client,EVFILT_READ,EV_DELETE,0,11)==0);
  CHECK(change(q1,client,EVFILT_SOCK,EV_DELETE,0,33)==0);
  close(client);close(peer);close(server);close(q1);close(q2);
  puts("shared READ/WRITE/SOCK, disable, enable, delete, half-close complete");
}
static void specific_notes(void) {
  int pair[2];CHECK(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);int q=kqueue();struct kevent event;
  unsigned flags=EV_ADD|EV_DISPATCH|EV_UDATA_SPECIFIC;
  CHECK(change(q,pair[0],EVFILT_READ,flags,0,101)==0);
  CHECK(change(q,pair[0],EVFILT_READ,flags,0,202)==0);
  CHECK(write(pair[1],"ab",2)==2);
  unsigned tags=0;
  for(int turn=0;turn<15&&tags!=3;++turn) {
    struct kevent events[8];struct timespec timeout={0,200000000};
    int n=kevent(q,NULL,0,events,8,&timeout);CHECK(n>=0);
    for(int i=0;i<n;++i)if(events[i].filter==EVFILT_READ) {
      if((uintptr_t)events[i].udata==101)tags|=1;
      if((uintptr_t)events[i].udata==202)tags|=2;
    }
  }
  CHECK(tags==3);char bytes[2];if(tags)CHECK(read(pair[0],bytes,2)==2);
  CHECK(change(q,pair[0],EVFILT_READ,EV_DELETE|EV_ENABLE|EV_UDATA_SPECIFIC,0,101)==0);
  CHECK(change(q,pair[0],EVFILT_READ,EV_ENABLE|EV_UDATA_SPECIFIC,0,202)==0);
  CHECK(write(pair[1],"c",1)==1);CHECK(wait_event(q,EVFILT_READ,0,202,&event));
  CHECK(change(q,pair[0],EVFILT_READ,EV_DELETE|EV_ENABLE|EV_UDATA_SPECIFIC,0,202)==0);
  close(pair[0]);close(pair[1]);close(q);puts("same-filter udata-specific fan-out complete");
}
static void refused(void) {
  struct sockaddr_in address;int bound=listener(&address,0),client=socket(AF_INET,SOCK_STREAM,0);
  CHECK(client>=0);CHECK(fcntl(client,F_SETFL,O_NONBLOCK)==0);
  int r=connect(client,(void*)&address,sizeof(address));
  if(r==-1&&errno==EINPROGRESS) {
    CHECK(ready(client,POLLOUT));int q=kqueue();struct kevent event;
    CHECK(change(q,client,EVFILT_SOCK,EV_ADD|EV_CLEAR,SOCK_CONNECTED|SOCK_DISCONNECTED,303)==0);
    int got=wait_event(q,EVFILT_SOCK,SOCK_DISCONNECTED,303,&event);CHECK(got);
    if(got)CHECK(!(event.fflags&SOCK_CONNECTED)&&(event.data&2));
    int error=0;socklen_t length=sizeof(error);
    CHECK(getsockopt(client,SOL_SOCKET,SO_ERROR,&error,&length)==0&&error==ECONNREFUSED);
    CHECK(change(q,client,EVFILT_SOCK,EV_DELETE,0,303)==0);close(q);
  } else CHECK(r==-1&&errno==ECONNREFUSED);
  close(client);close(bound);puts("refused connection preserves SO_ERROR complete");
}
static void before_connect(void) {
  struct sockaddr_in address;int server=listener(&address,1),client=socket(AF_INET,SOCK_STREAM,0),q=kqueue();
  CHECK(fcntl(client,F_SETFL,O_NONBLOCK)==0);
  CHECK(change(q,client,EVFILT_READ,EV_ADD|EV_DISPATCH,0,405)==0);
  CHECK(change(q,client,EVFILT_SOCK,EV_ADD|EV_CLEAR,SOCK_CONNECTED,404)==0);
  CHECK(quiet(q)); // Writable/unconnected TCP must never masquerade as connected.
  int r=connect(client,(void*)&address,sizeof(address));CHECK(r==0||(r==-1&&errno==EINPROGRESS));
  struct kevent event;CHECK(wait_event(q,EVFILT_SOCK,SOCK_CONNECTED,404,&event));CHECK(quiet(q));
  CHECK(ready(server,POLLIN));int peer=accept(server,NULL,NULL);CHECK(peer>=0);
  CHECK(change(q,client,EVFILT_SOCK,EV_DELETE,0,404)==0);
  CHECK(change(q,client,EVFILT_READ,EV_DELETE,0,405)==0);
  if(peer>=0)close(peer);close(client);close(server);close(q);
  puts("pre-connect registration has no false or repeated CONNECTED complete");
}
int main(void) {
  setbuf(stdout,NULL);alarm(35);
  multiplex();specific_notes();refused();before_connect();
  int p[2],q=kqueue();CHECK(pipe(p)==0);
  CHECK(change(q,p[0],EVFILT_SOCK,EV_ADD,SOCK_CONNECTED,0)==ENOTSOCK);
  CHECK(change(q,-1,EVFILT_SOCK,EV_ADD,SOCK_CONNECTED,0)==EBADF);
  close(p[0]);close(p[1]);close(q);
  printf("failures=%d\n",failures);if(!failures)puts("done");return failures?1:0;
}
