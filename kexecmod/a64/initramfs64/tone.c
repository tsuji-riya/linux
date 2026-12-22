/*
 * First sound test without alsa-lib: 1 kHz, one second left, one second right.
 * Built in the kernel tree with: aarch64-linux-gnu-gcc -Os -static -nostdlib -nostdinc -Itools/include/nolibc -idirafter /usr/include -idirafter /usr/include/aarch64-linux-gnu -include nolibc.h
 */
#include <sound/asound.h>

static short buf[48000 * 2];

static struct snd_mask *mask(struct snd_pcm_hw_params *p, int n)
{
	return &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static void set(struct snd_pcm_hw_params *p, int n, unsigned int v)
{
	struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = i->max = v;
	i->integer = 1;
}

int main(void)
{
	static const short quarter[13] = { 0, 1044, 2071, 3061, 4000, 4870,
		5657, 6347, 6928, 7391, 7727, 7932, 8000 };
	static struct snd_pcm_hw_params p;
	struct snd_pcm_info info;
	struct snd_xferi x;
	char path[] = "/dev/snd/pcmC0D0p";
	int fd = -1, c, i, k, v;

	for (c = 0; c < 8; c++) {
		path[13] = '0' + c;
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		memset(&info, 0, sizeof(info));
		if (!ioctl(fd, SNDRV_PCM_IOCTL_INFO, &info) &&
		    !strcmp((char *)info.id, "HDMI"))
			break;
		close(fd);
		fd = -1;
	}
	if (fd < 0) {
		printf("tone: no HDMI sound device\n");
		return 1;
	}

	for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK; i++)
		memset(&p.masks[i], 0xff, sizeof(p.masks[i]));
	for (i = 0; i < (int)(sizeof(p.intervals) / sizeof(p.intervals[0])); i++)
		p.intervals[i].max = ~0U;
	p.rmask = ~0U;
	memset(mask(&p, SNDRV_PCM_HW_PARAM_ACCESS), 0, sizeof(struct snd_mask));
	mask(&p, SNDRV_PCM_HW_PARAM_ACCESS)->bits[0] = 1 << SNDRV_PCM_ACCESS_RW_INTERLEAVED;
	memset(mask(&p, SNDRV_PCM_HW_PARAM_FORMAT), 0, sizeof(struct snd_mask));
	mask(&p, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0] = 1 << SNDRV_PCM_FORMAT_S16_LE;
	set(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	set(&p, SNDRV_PCM_HW_PARAM_RATE, 48000);
	set(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 1024);
	set(&p, SNDRV_PCM_HW_PARAM_PERIODS, 4);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) ||
	    ioctl(fd, SNDRV_PCM_IOCTL_PREPARE, 0)) {
		printf("tone: setup failed, errno %d\n", errno);
		return 1;
	}

	for (c = 0; c < 2; c++) {
		for (i = 0; i < 48000; i++) {
			k = i % 48;
			v = quarter[k % 24 <= 12 ? k % 24 : 24 - k % 24];
			buf[2 * i + c] = k < 24 ? v : -v;
			buf[2 * i + !c] = 0;
		}
		for (i = 0; i < 48000; i += x.result) {
			x.buf = buf + 2 * i;
			x.frames = 48000 - i;
			if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x)) {
				printf("tone: write failed after %d frames, errno %d\n",
				       i, errno);
				return 1;
			}
		}
		printf("tone: %s done\n", c ? "right" : "left");
	}
	ioctl(fd, SNDRV_PCM_IOCTL_DRAIN, 0);
	return 0;
}
