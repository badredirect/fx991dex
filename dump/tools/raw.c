#include <stdio.h>
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "rpi/gpio.h"
#include "link.h"
struct rpi_gpio g;char e[200];static int D;
#define CLK (1u<<5)
#define DAT (1u<<13)
#define SET g.reg[7]
#define CLR g.reg[10]
#define LEV g.reg[13]
static inline void w(int n){for(volatile int i=0;i<n;i++);}
static void dir(int o){rpi_gpio_fsel(&g,13,o);}
static inline void bit(int b){CLR=CLK;if(b)SET=DAT;else CLR=DAT;(void)LEV;w(D);SET=CLK;(void)LEV;w(D);}
static void wr(int r,int v){unsigned x=(unsigned)(r&127)<<17|v;for(int i=23;i>=0;i--)bit(x>>i&1);}
/* late: also sample just after the rising edge */
static unsigned rd(int r,unsigned*late){int a=(r&127)<<1|1;for(int i=7;i>=0;i--)bit(a>>i&1);unsigned v=0,l=0;for(int i=0;i<16;i++){CLR=CLK;if(!i)dir(0);(void)LEV;w(D);v=v<<1|!!(LEV&DAT);SET=CLK;l=l<<1|!!(LEV&DAT);w(D);}dir(1);*late=l;return v;}
int main(){if(rpi_gpio_open(&g,e,200)){puts(e);return 1;}
struct{int p;char z[64];}sp={80,{0}};if(syscall(SYS_sched_setscheduler,0,1,&sp))puts("no realtime");
unsigned long long a=mono_now_ns();for(int i=0;i<1000;i++)mono_spin_ns(100);printf("a 100 ns wait really takes %llu ns\n",(mono_now_ns()-a)/1000);
rpi_gpio_output(&g,5,1);rpi_gpio_pull(&g,13,2);rpi_gpio_output(&g,13,0);mono_sleep_us(1000);
int ds[]={0,2,5,10,20,50,100,300,1000};int rs[]={0,1,10,100};
for(int k=0;k<9;k++){D=ds[k];a=mono_now_ns();SET=CLK;for(int i=0;i<200;i++)w(D);unsigned hp=(mono_now_ns()-a)/200;printf("half clock ~%u ns:",hp);
 for(int j=0;j<4;j++){if(rs[j]){CLR=CLK;mono_sleep_us(rs[j]*1000);SET=CLK;mono_sleep_us(j==3?300000:1000);}
  unsigned l0,l1,v0,v1;wr(0,0xAAFE);v0=rd(0,&l0);v1=rd(0,&l1);printf("  [reset %d ms] %04x %04x late %04x %04x",rs[j],v0,v1,l0,l1);}
 puts("");}
rpi_gpio_fsel(&g,13,0);SET=CLK;rpi_gpio_fsel(&g,5,0);rpi_gpio_pull(&g,5,1);rpi_gpio_close(&g);}
