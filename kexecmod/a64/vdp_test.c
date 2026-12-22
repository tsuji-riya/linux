/* host self-check: cc -o /tmp/vdp_test vdp_test.c && /tmp/vdp_test */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32; typedef uint16_t u16;
#define __iomem
#define ARRAY_SIZE(a) ((int)(sizeof(a) / sizeof((a)[0])))
static uint8_t regs[0x10000];
static int nwrites;
static u32 readl(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static void writel(u32 v, void *p) { assert((uint8_t *)p < regs + sizeof(regs)); memcpy(p, &v, 4); nwrites++; }
#include "vdp.h"
#define R(o) readl(regs + (o))
static void android(void)	/* state seen in the memory dump */
{
	memset(regs, 0, sizeof(regs));
	writel(0xc2c0c068, regs + 0x7000);		/* main screen, decompression on */
	writel(0x0237a000, regs + 0x7010);
	writel(0x12340270, regs + 0x701c);
	writel(0xc0000000, regs + 0x7800);		/* CVBS layer */
	writel(0x80000001, regs + 0x9400);		/* write-back */
	writel(0x80000000, regs + 0x1000);		/* video layer 1 */
	nwrites = 0;
}
int main(void)
{
	android(); vdp_take_over(regs, 0x7ca63000);
	assert(R(0x9400) == 1 && R(0x9404) == 1);
	assert(R(0x7800) == 0x40000000 && R(0x7804) == 1);
	assert(R(0x1000) == 0 && R(0x1700) == 1);
	assert(R(0x7000) == 0xc0c0c060 && R(0x7004) == 1);
	assert(R(0x7010) == 0x7ca63000 && R(0x701c) == 0x123401e0 && R(0x7028) == 3);
	assert(R(0x9004) == 0 && R(0x0f00) == 0 && nwrites == 11);	/* idle units untouched */
	android(); vdp_take_over(regs, 0);
	assert(R(0x7000) == 0x42c0c068 && R(0x7004) == 1 && R(0x7010) == 0x0237a000 && !(R(0x9400) >> 31));
	puts("vdp_test ok");
}
