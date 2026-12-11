/* Host-side check for the image decoders.  Reads one image, writes the
   decoded pixels as a tiny binary format (u32 width, u32 height, then RGBA
   bytes) so a Python script can compare them against Pillow. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "img.h"

static u32 scratch[4 * 1024 * 1024];

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: imgtest <image> <out>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) {
        fclose(f);
        return 2;
    }
    unsigned char *buf = malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return 2;
    }
    fclose(f);

    Img img;
    memset(&img, 0, sizeof(img));
    int ok = img_decode(buf, (int)n, scratch,
                        (int)(sizeof(scratch) / sizeof(scratch[0])), &img);
    free(buf);
    if (!ok) {
        printf("FAIL\n");
        return 1;
    }

    FILE *o = fopen(argv[2], "wb");
    if (!o)
        return 2;
    u32 wh[2] = { (u32)img.w, (u32)img.h };
    fwrite(wh, sizeof(wh), 1, o);
    for (int i = 0; i < img.w * img.h; i++) {
        u32 p = img.px[i];
        unsigned char rgba[4] = {
            (unsigned char)((p >> 16) & 255),
            (unsigned char)((p >> 8) & 255),
            (unsigned char)(p & 255),
            (unsigned char)((p >> 24) & 255)
        };
        fwrite(rgba, 1, 4, o);
    }
    fclose(o);
    printf("%d %d\n", img.w, img.h);
    return 0;
}
