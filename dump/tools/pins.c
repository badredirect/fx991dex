#include <stdio.h>
#include "rpi/gpio.h"
#include "link.h"
struct rpi_gpio g;char e[200];
int lv(int p){int n=0;for(int i=0;i<1000;i++){n+=(g.reg[13]>>p)&1;mono_sleep_us(100);}return n/10;}
int main(){if(rpi_gpio_open(&g,e,200)){puts(e);return 1;}int ps[]={5,13,6,19};for(int i=0;i<4;i++)rpi_gpio_fsel(&g,ps[i],0);
for(int i=0;i<4;i++){int p=ps[i];printf("GPIO%-2d%s",p,i<2?"       ":" unused");for(int k=0;k<3;k++){rpi_gpio_pull(&g,p,k);mono_sleep_us(20000);printf(" %s %3d%%",k==0?"none":k==1?"up":"down",lv(p));}puts("");rpi_gpio_pull(&g,p,p<9?1:2);}rpi_gpio_close(&g);}
