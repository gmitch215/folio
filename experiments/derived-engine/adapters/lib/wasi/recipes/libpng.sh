. /recipes/env.sh
unpack libpng libpng-1.6.59.tar.gz
mkdir -p /work/zl && tar -xzf /src/zlib-1.4.tar.gz -C /work/zl --strip-components=1
ZS=$(ls /work/zl/*.c | grep -v -E '/(example|minigzip|infcover|zpipe)')
cp scripts/pnglibconf.h.prebuilt pnglibconf.h
PS=$(ls png*.c | grep -v pngtest)
cat > /work/pngscale.c << 'EOC'
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
	png_image img;
	memset(&img, 0, sizeof img);
	img.version = PNG_IMAGE_VERSION;
	if (argc < 3 || !png_image_begin_read_from_file(&img, argv[1])) { fprintf(stderr, "read begin failed\n"); return 1; }
	img.format = PNG_FORMAT_RGB;
	size_t n = PNG_IMAGE_SIZE(img);
	unsigned char *buf = malloc(n);
	if (!buf || !png_image_finish_read(&img, NULL, buf, 0, NULL)) { fprintf(stderr, "read failed\n"); return 1; }
	unsigned w = img.width, h = img.height, w2 = w / 2, h2 = h / 2;
	unsigned char *o = malloc((size_t)w2 * h2 * 3);
	for (unsigned y = 0; y < h2; y++)
		for (unsigned x = 0; x < w2; x++)
			for (int c = 0; c < 3; c++) {
				unsigned s = buf[((size_t)(2 * y) * w + 2 * x) * 3 + c] + buf[((size_t)(2 * y) * w + 2 * x + 1) * 3 + c]
					+ buf[((size_t)(2 * y + 1) * w + 2 * x) * 3 + c] + buf[((size_t)(2 * y + 1) * w + 2 * x + 1) * 3 + c];
				o[((size_t)y * w2 + x) * 3 + c] = (s + 2) / 4;
			}
	png_image out;
	memset(&out, 0, sizeof out);
	out.version = PNG_IMAGE_VERSION;
	out.width = w2;
	out.height = h2;
	out.format = PNG_FORMAT_RGB;
	if (!png_image_write_to_file(&out, argv[2], 0, o, 0, NULL)) { fprintf(stderr, "write failed\n"); return 1; }
	printf("%ux%u -> %ux%u\n", w, h, w2, h2);
	return 0;
}
EOC
F="-I. -I/work/zl -DHAVE_UNISTD_H -DHAVE_STDARG_H -DPNG_ARM_NEON_OPT=0 -DPNG_INTEL_SSE_OPT=0"
$CCW $WFLAGS $EH $F $PS $ZS /work/pngscale.c -o /out/libpng/pngscale.wasm $WLIBS -lsetjmp
gcc -O2 $F $PS $ZS /work/pngscale.c -lm -o /out/libpng/pngscale.native
