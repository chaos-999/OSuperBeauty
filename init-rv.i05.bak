/* Run only inotify05 under both libcs (debug timing run). */
#include "types.h"
#include "fs/stat.h"
#include "user/user.h"
#include "fs/fcntl.h"
#define CONSOLE 1
static void sjoin(char *d,const char*a,const char*b){int i=0;while(*a)d[i++]=*a++;while(*b)d[i++]=*b++;d[i]=0;}
static void run_one(const char *libc, const char *name) {
    char path[128], tmp[128];
    sjoin(tmp, libc, "/ltp/testcases/bin/"); sjoin(path, tmp, name);
    printf("RUN %s %s\n", libc, name);
    struct timespec c0,c1; clock_gettime(1,&c0);
    unlinkat(AT_FDCWD, "/tmp/p.out", 0);
    int pid=fork();
    if(pid==0){close(1);close(2);int fd=open("/tmp/p.out",O_CREAT|O_TRUNC|O_RDWR,0644);if(fd>=0)dup(1);
        char*av[]={(char*)name,0};char*ev[]={libc[1]=='m'?"LD_LIBRARY_PATH=/musl/lib":"LD_LIBRARY_PATH=/glibc/lib",0};
        execve(path,av,ev);exit(127);}
    int st=0; if(pid>0){waitpid(pid,&st,0);} 
    clock_gettime(1,&c1);
    printf("DONE %s %s st=%d ms=%ld\n", libc, name, st&0xff,(c1.tv_sec-c0.tv_sec)*1000+(c1.tv_nsec-c0.tv_nsec)/1000000);
    kill(-1,9); for(int i=0;i<100;i++){int s2;if(waitpid(-1,&s2,1)<0)break;}
}
int main(void){
    if(open("console",O_RDWR)<0){mknod("console",CONSOLE,0);open("console",O_RDWR);} dup(0);dup(0);
    mkdirat(AT_FDCWD,"/tmp",0777); mkdirat(AT_FDCWD,"/boot",0755);
    int cfg=open("/boot/config-4.19.0",O_CREAT|O_WRONLY|O_TRUNC,0644);
    if(cfg>=0){const char*cs="CONFIG_EXT4_FS=y\nCONFIG_64BIT=y\n";write(cfg,cs,strlen(cs));close(cfg);}
    mkdirat(AT_FDCWD,"/dev",0777); mknod("/dev/null",1,3);
    mkdirat(AT_FDCWD,"/lib",0755); mkdirat(AT_FDCWD,"/lib64",0755);
    mkdirat(AT_FDCWD,"/usr",0755); mkdirat(AT_FDCWD,"/usr/lib64",0755);
    linkat(AT_FDCWD,"/musl/lib/libc.so",AT_FDCWD,"/lib/ld-musl-riscv64.so.1",0);
    linkat(AT_FDCWD,"/glibc/lib/ld-linux-riscv64-lp64d.so.1",AT_FDCWD,"/lib/ld-linux-riscv64-lp64d.so.1",0);
    linkat(AT_FDCWD,"/glibc/lib/libc.so.6",AT_FDCWD,"/lib/libc.so.6",0);
    linkat(AT_FDCWD,"/musl/lib/libc.so",AT_FDCWD,"/lib64/ld-musl-loongarch-lp64d.so.1",0);
    linkat(AT_FDCWD,"/glibc/lib/ld-linux-loongarch-lp64d.so.1",AT_FDCWD,"/lib64/ld-linux-loongarch-lp64d.so.1",0);
    linkat(AT_FDCWD,"/glibc/lib/ld-linux-loongarch-lp64d.so.1",AT_FDCWD,"/usr/lib64/ld-linux-loongarch-lp64d.so.1",0);
    linkat(AT_FDCWD,"/glibc/lib/libc.so.6",AT_FDCWD,"/usr/lib64/libc.so.6",0);
    printf("=== micro inotify05 ===\n");
    run_one("/musl","inotify05");
    printf("MICRO DONE\n");
    for(;;){struct timespec ms={0,100000000};nanosleep(&ms,0);}
}
