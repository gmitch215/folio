. /recipes/env.sh
unpack libsodium libsodium-1.0.22.tar.gz
cat > /work/sodium-hash.c << 'EOC'
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void hex(const char *n, const unsigned char *d, size_t l) {
	printf("%s ", n);
	for (size_t i = 0; i < l; i++) printf("%02x", d[i]);
	printf("\n");
}
int main(int argc, char **argv) {
	if (sodium_init() < 0 || argc < 3) return 1;
	FILE *f = fopen(argv[1], "rb");
	if (!f) return 1;
	unsigned long mem = strtoul(argv[2], NULL, 10);
	crypto_hash_sha256_state s256;
	crypto_hash_sha512_state s512;
	crypto_generichash_state gh;
	crypto_onetimeauth_state ot;
	unsigned char key[32], nonce[8], h256[32], h512[64], hg[32], mac[16];
	for (int i = 0; i < 32; i++) key[i] = (unsigned char)(i * 7 + 1);
	memset(nonce, 9, sizeof nonce);
	crypto_hash_sha256_init(&s256);
	crypto_hash_sha512_init(&s512);
	crypto_generichash_init(&gh, NULL, 0, 32);
	crypto_onetimeauth_init(&ot, key);
	unsigned char *buf = malloc(1 << 16), *enc = malloc(1 << 16), *ctx = NULL;
	unsigned char xh[32];
	crypto_generichash_state xs;
	crypto_generichash_init(&xs, NULL, 0, 32);
	size_t n;
	unsigned long long ctr = 0;
	while ((n = fread(buf, 1, 1 << 16, f)) > 0) {
		crypto_hash_sha256_update(&s256, buf, n);
		crypto_hash_sha512_update(&s512, buf, n);
		crypto_generichash_update(&gh, buf, n);
		crypto_onetimeauth_update(&ot, buf, n);
		crypto_stream_chacha20_xor_ic(enc, buf, n, nonce, ctr, key);
		ctr += (n + 63) / 64;
		crypto_generichash_update(&xs, enc, n);
	}
	(void)ctx;
	crypto_hash_sha256_final(&s256, h256);
	crypto_hash_sha512_final(&s512, h512);
	crypto_generichash_final(&gh, hg, 32);
	crypto_onetimeauth_final(&ot, mac);
	crypto_generichash_final(&xs, xh, 32);
	hex("sha256", h256, 32);
	hex("sha512", h512, 64);
	hex("blake2b", hg, 32);
	hex("poly1305", mac, 16);
	hex("chacha20", xh, 32);
	unsigned char salt[crypto_pwhash_SALTBYTES], dk[32];
	memset(salt, 5, sizeof salt);
	if (crypto_pwhash(dk, 32, "folio", 5, salt, 2, mem * 1024UL, crypto_pwhash_ALG_ARGON2ID13) != 0) return 2;
	hex("argon2id", dk, 32);
	unsigned char pk[32], sk[64], sig[64];
	unsigned char seed[32];
	memcpy(seed, h256, 32);
	crypto_sign_seed_keypair(pk, sk, seed);
	crypto_sign_detached(sig, NULL, h512, 64, sk);
	hex("ed25519", sig, 64);
	hex("verify", (const unsigned char *)(crypto_sign_verify_detached(sig, h512, 64, pk) == 0 ? "\x01" : "\x00"), 1);
	return 0;
}
EOC
mkdir -p /work/ls-w /work/ls-n && cd /work/ls-w
CC="$CCW $WFLAGS" CFLAGS="" LIBS="$WLIBS" /work/libsodium/configure --host=wasm32-wasi --disable-shared --enable-static --disable-ssp --without-pthreads --prefix=/work/ls-w/prefix > configure.log 2>&1 || tail -20 configure.log
make -j4 > make.log 2>&1 && make install > install.log 2>&1 || tail -20 make.log
$CCW $WFLAGS -I/work/ls-w/prefix/include /work/sodium-hash.c /work/ls-w/prefix/lib/libsodium.a -o /out/libsodium/sodium-hash.wasm $WLIBS
cd /work/ls-n && /work/libsodium/configure --disable-shared --enable-static --prefix=/work/ls-n/prefix > configure.log 2>&1 && make -j4 > make.log 2>&1 && make install > install.log 2>&1
gcc -O2 -I/work/ls-n/prefix/include /work/sodium-hash.c /work/ls-n/prefix/lib/libsodium.a -o /out/libsodium/sodium-hash.native
