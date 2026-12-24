CC = gcc
CFLAGS = -O2 -Wall -Wextra -fPIC -D_GNU_SOURCE
LDFLAGS_HOST = -lva -lva-drm -lpthread
LDFLAGS_DRV = -shared -lva -lpthread

all: aurora_media_host aurora_virt_drv_video.so

aurora_media_host: aurora_media_host.c proto.h
	$(CC) $(CFLAGS) -o $@ aurora_media_host.c $(LDFLAGS_HOST)

aurora_virt_drv_video.so: aurora_virt_drv_video.c proto.h
	$(CC) $(CFLAGS) -o $@ aurora_virt_drv_video.c $(LDFLAGS_DRV)

clean:
	rm -f aurora_media_host aurora_virt_drv_video.so
