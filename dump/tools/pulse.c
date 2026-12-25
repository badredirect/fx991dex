#include <stdio.h>
#include "rpi/gpio.h"
#include "link.h"
struct rpi_gpio g;char e[200];
#define L(p) ((g.reg[13]>>(p))&1)
int main(){int bad=0;if(rpi_gpio_open(&g,e,200)){puts(e);return 1;}
int ps[]={5,13};for(int i=0;i<2;i++){int p=ps[i],q=ps[1-i];rpi_gpio_fsel(&g,p,0);rpi_gpio_fsel(&g,q,0);rpi_gpio_pull(&g,p,0);rpi_gpio_pull(&g,q,0);
for(int k=0;k<3;k++){rpi_gpio_output(&g,p,1);unsigned long long a=mono_now_ns();long up=-1;while(mono_now_ns()-a<2000000){if(L(p)){up=mono_now_ns()-a;break;}}
 mono_spin_ns(20000);int still=L(p),other=L(q);rpi_gpio_fsel(&g,p,0);a=mono_now_ns();while(L(p)&&mono_now_ns()-a<20000000);long dn=mono_now_ns()-a;if(!still)bad=1;
 printf("GPIO%d pulse %d: high after %ld ns (-1 = never in 2 ms), other pin %d, falls after %ld ns\n",p,k+1,up,other,still?dn:0);mono_sleep_us(200000);}
rpi_gpio_pull(&g,p,p==5?1:2);rpi_gpio_pull(&g,q,q==5?1:2);}
rpi_gpio_close(&g);return bad?3:0;}
