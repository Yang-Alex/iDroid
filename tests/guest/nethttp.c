// Real end-to-end guest DNS -> TCP -> HTTP. No fixed IP or simulated response.
#include <sys/socket.h>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
static int wait_fd(int fd, short events) { struct pollfd p={fd,events,0};return poll(&p,1,5000)>0; }
int main(void) {
 setbuf(stdout,NULL);
 struct addrinfo hints={0},*answers=NULL;hints.ai_socktype=SOCK_STREAM;hints.ai_family=AF_UNSPEC;
 int e=getaddrinfo("example.com","80",&hints,&answers);
 printf("guest DNS example.com: %d\n",e);if(e)return 1;
 int fd=-1;
 for(struct addrinfo*a=answers;a;a=a->ai_next){
  int candidate=socket(a->ai_family,a->ai_socktype,a->ai_protocol);if(candidate<0)continue;
  fcntl(candidate,F_SETFL,O_NONBLOCK);int r=connect(candidate,a->ai_addr,a->ai_addrlen);
  if(r<0&&errno==EINPROGRESS&&wait_fd(candidate,POLLOUT)){int err=0;socklen_t n=sizeof err;r=getsockopt(candidate,SOL_SOCKET,SO_ERROR,&err,&n);if(err)r=-1;}
  if(r==0){fd=candidate;printf("guest TCP connected family=%d\n",a->ai_family);break;}close(candidate);
 }
 freeaddrinfo(answers);if(fd<0){puts("FAIL TCP");return 1;}
 const char req[]="GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n";
 size_t sent=0;while(sent<sizeof req-1){if(!wait_fd(fd,POLLOUT)){close(fd);return 1;}ssize_t n=send(fd,req+sent,sizeof req-1-sent,0);if(n<=0){close(fd);return 1;}sent+=(size_t)n;}
 char response[16384];size_t used=0;
 for(int reads=0;reads<32&&used<sizeof response-1;reads++){
  if(!wait_fd(fd,POLLIN))break;ssize_t n=recv(fd,response+used,sizeof response-1-used,0);
  if(n==0)break;if(n<0){if(errno==EAGAIN)continue;break;}used+=(size_t)n;
 }
 close(fd);response[used]=0;char*line=strstr(response,"\r\n");if(line)*line=0;
 int ok=(strstr(response," 200 ")!=NULL);printf("guest HTTP: %s bytes=%zu\n",response,used);
 puts(ok?"PASS guest Internet HTTP":"FAIL HTTP status");return ok?0:1;
}
