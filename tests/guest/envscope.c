// Exercise CLI environment scope through the real guest loader.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc,char **argv){
 if(argc>1 && !strcmp(argv[1],"--exec")){
  execl(argv[0],argv[0],argc>2?argv[2]:"present",NULL);
  perror("exec");return 1;
 }
 const char *value=getenv("IDROID_SCOPE_CHECK");
 int absent=argc==2 && !strcmp(argv[1],"absent");
 int ok=absent ? value==NULL : value && !strcmp(value,"preserved");
 printf("guest environment %s: %s\n",absent?"absent":"preserved",ok?"ok":"FAILED");
 if(ok)puts("done");return ok?0:1;
}
