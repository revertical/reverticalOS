/* Host harness: verifies the kernel's crypto against published vectors.
 *
 *   tools/hosttest/build.sh
 *
 * Building the same sources that go into the kernel against NIST/RFC test
 * vectors is the only way to trust them without booting a machine.
 */
#include <stdio.h>
#include <string.h>
#include "sha256.h"
#include "aes.h"
#include "x25519.h"

static int failures;

static void hex(const u8 *p, int n, char *out)
{
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        out[i * 2] = d[p[i] >> 4];
        out[i * 2 + 1] = d[p[i] & 15];
    }
    out[n * 2] = 0;
}

static void unhex(const char *s, u8 *out, int n)
{
    for (int i = 0; i < n; i++) {
        u8 v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[i * 2 + k];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (u8)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (u8)(c - 'a' + 10);
            else v |= (u8)(c - 'A' + 10);
        }
        out[i] = v;
    }
}

static void expect(const char *name, const u8 *got, const char *want_hex,
                   int n)
{
    char a[160], b[160];
    hex(got, n, a);
    for (int i = 0; i < n * 2; i++) b[i] = want_hex[i];
    b[n * 2] = 0;
    if (strcmp(a, b) == 0) {
        printf("  ok   %s\n", name);
    } else {
        printf("  FAIL %s\n       got  %s\n       want %s\n", name, a, b);
        failures++;
    }
}

static void test_sha256(void)
{
    u8 out[32];

    sha256("abc", 3, out);
    expect("sha256(abc)", out,
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32);

    sha256("", 0, out);
    expect("sha256(empty)", out,
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 32);

    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(m, (u32)strlen(m), out);
    expect("sha256(448-bit)", out,
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", 32);

    /* RFC 4231 case 1 */
    u8 key[20];
    memset(key, 0x0b, sizeof(key));
    hmac_sha256(key, 20, "Hi There", 8, out);
    expect("hmac-sha256(rfc4231 #1)", out,
           "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7", 32);
}

static void test_aes(void)
{
    u8 key[16], iv[12], tag[16], ct[32];
    memset(key, 0, 16);
    memset(iv, 0, 12);

    aes128_gcm_encrypt(key, iv, 0, 0, 0, 0, 0, tag);
    expect("aes-128-gcm empty tag", tag,
           "58e2fccefa7e3061367f1d57a4e7455a", 16);

    u8 pt[16];
    memset(pt, 0, 16);
    aes128_gcm_encrypt(key, iv, 0, 0, pt, 16, ct, tag);
    expect("aes-128-gcm zero ct", ct,
           "0388dace60b6a392f328c2b971b2fe78", 16);
    expect("aes-128-gcm zero tag", tag,
           "ab6e47d42cec13bdf53a67b21257bddf", 16);

    /* NIST GCM test case 4: AAD + 60-byte plaintext. */
    unhex("feffe9928665731c6d6a8f9467308308", key, 16);
    unhex("cafebabefacedbaddecaf888", iv, 12);
    u8 plain[60];
    unhex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
          "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255",
          plain, 60);
    u8 aad[20];
    unhex("feedfacedeadbeeffeedfacedeadbeefabaddad2", aad, 20);
    u8 out[60];
    aes128_gcm_encrypt(key, iv, aad, 20, plain, 60, out, tag);
    expect("aes-128-gcm aad ct", out,
           "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
           "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091473f5985", 60);
    expect("aes-128-gcm aad tag", tag,
           "5bc94fbc3221a5db94fae95ae7121a47", 16);

    u8 back[60];
    if (aes128_gcm_decrypt(key, iv, aad, 20, out, 60, back, tag) == 0 &&
        memcmp(back, plain, 60) == 0)
        printf("  ok   aes-128-gcm round trip\n");
    else {
        printf("  FAIL aes-128-gcm round trip\n");
        failures++;
    }

    tag[0] ^= 1;
    if (aes128_gcm_decrypt(key, iv, aad, 20, out, 60, back, tag) != 0)
        printf("  ok   aes-128-gcm rejects bad tag\n");
    else {
        printf("  FAIL aes-128-gcm accepts bad tag\n");
        failures++;
    }
}

static void test_x25519(void)
{
    u8 scalar[32], point[32], out[32];

    unhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4",
          scalar, 32);
    unhex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c",
          point, 32);
    x25519(out, scalar, point);
    expect("x25519 rfc7748 #1", out,
           "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552", 32);

    unhex("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d",
          scalar, 32);
    unhex("e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493",
          point, 32);
    x25519(out, scalar, point);
    expect("x25519 rfc7748 #2", out,
           "95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957", 32);

    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",
          scalar, 32);
    x25519_base(out, scalar);
    expect("x25519 basepoint", out,
           "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", 32);

    /* Diffie-Hellman agreement */
    u8 a[32], b[32], A[32], B[32], s1[32], s2[32];
    for (int i = 0; i < 32; i++) { a[i] = (u8)(i + 1); b[i] = (u8)(0x80 + i); }
    a[0] &= 248; a[31] &= 127; a[31] |= 64;
    b[0] &= 248; b[31] &= 127; b[31] |= 64;
    x25519_base(A, a);
    x25519_base(B, b);
    x25519(s1, a, B);
    x25519(s2, b, A);
    if (memcmp(s1, s2, 32) == 0)
        printf("  ok   x25519 shared secret\n");
    else {
        printf("  FAIL x25519 shared secret\n");
        failures++;
    }
}

int main(void)
{
    printf("sha256 / hmac\n");
    test_sha256();
    printf("aes-128-gcm\n");
    test_aes();
    printf("x25519\n");
    test_x25519();
    printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
