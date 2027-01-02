// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <module/module.h>

#include <cpu/state.h>
#include <io/io.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <util/bytes.h>
#include <util/warning.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/params.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <spdlog/fmt/bin_to_hex.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

constexpr size_t NPDRM_PACKAGE_CONTEXT_COUNT = 6;
constexpr uint32_t NPDRM_PACKAGE_CONTEXT_FLAG = 0x100;
constexpr uint32_t NPDRM_PACKAGE_FINALIZE_FLAG = 0x200;
constexpr uint32_t NPDRM_PACKAGE_UNWRAP_FLAG = 0x1000;
constexpr uint32_t NPDRM_PACKAGE_DECRYPT_SIGN_FLAG = 0x2000;
constexpr uint32_t NPDRM_PACKAGE_DECRYPT_UNWRAP_FLAG = 0x4000;
constexpr size_t NPDRM_PACKAGE_RSA_BLOCK_SIZE = 0x100;
constexpr size_t NPDRM_PACKAGE_UNWRAPPED_KEY_SIZE = 0x90;
constexpr size_t NPDRM_PACKAGE_UNWRAPPED_KEY_MATERIAL_SIZE = 0x60;
constexpr size_t NPDRM_PACKAGE_CONTENT_ID_SIZE = 0x30;
constexpr size_t NPDRM_PACKAGE_CHECK_SIZE = 0x8000;
constexpr size_t NPDRM_PACKAGE_DECRYPT_CHUNK_SIZE = 0x10000;
constexpr size_t NPDRM_PACKAGE_HASH_TRANSFORM_CHUNK_SIZE = 0x10000;
constexpr uint32_t NPDRM_PACKAGE_HASH_TRANSFORM_SHA1 = 0x40000000;

static_assert(sizeof(SceNpDrmLicense) == 0x200);

enum SceNpDrmPackageErrorCode : uint32_t {
    SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER = 0x80871003,
    SCE_NPDRM_PACKAGE_ERROR_INVALID_SIGNATURE = 0x80871004,
    SCE_NPDRM_PACKAGE_ERROR_INVALID_KEY_ID = 0x80871006,
    SCE_NPDRM_PACKAGE_ERROR_UNSUPPORTED_PACKAGE = 0x80871007,
    SCE_NPDRM_PACKAGE_ERROR_BUFFER_TOO_SMALL = 0x80871014,
    SCE_NPDRM_PACKAGE_ERROR_INVALID_CONTEXT_ID = 0x8087101C,
    SCE_NPDRM_PACKAGE_ERROR_CONTENT_ID_MISMATCH = 0x8087101D,
    SCE_NPDRM_PACKAGE_ERROR_RIF_SIGNATURE_FAILED = 0x8087101E,
    SCE_NPDRM_PACKAGE_ERROR_KEY_DECRYPT_FAILED = 0x8087101F,
    SCE_NPDRM_PACKAGE_ERROR_INVALID_KEY_METADATA = 0x80871020,
    SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT = 0x80871800
};

constexpr int32_t package_error_result(SceNpDrmPackageErrorCode error) {
    return static_cast<int32_t>(static_cast<uint32_t>(error));
}

struct NpDrmPackageHashTransformContext {
    std::array<uint32_t, 8> state;
    uint64_t length;
};

static_assert(sizeof(NpDrmPackageHashTransformContext) == 0x28);

static int32_t transform_package_hash(MemState &mem, Ptr<const uint8_t> buffer, uint32_t size,
    Ptr<NpDrmPackageHashTransformContext> context_ptr, uint32_t flags) {
    if (!buffer || !size || !context_ptr)
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT);
    if (static_cast<uint64_t>(buffer.address()) + size > (uint64_t{ 1 } << 32)
        || static_cast<uint64_t>(context_ptr.address()) + sizeof(NpDrmPackageHashTransformContext) > (uint64_t{ 1 } << 32))
        return SCE_ERROR_ERRNO_EFAULT;
    NpDrmPackageHashTransformContext context{};
    if (!read_guest_memory(mem, context_ptr.address(), &context, sizeof(context)))
        return SCE_ERROR_ERRNO_EFAULT;

    const uint64_t added_bits = static_cast<uint64_t>(size) * 8;
    if (context.length > std::numeric_limits<uint64_t>::max() - added_bits)
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT);

    const bool use_sha1 = (flags & NPDRM_PACKAGE_HASH_TRANSFORM_SHA1) != 0;
    SHA_CTX sha1_context{};
    SHA256_CTX sha256_context{};
    if (use_sha1) {
        sha1_context.h0 = byte_swap(context.state[0]);
        sha1_context.h1 = byte_swap(context.state[1]);
        sha1_context.h2 = byte_swap(context.state[2]);
        sha1_context.h3 = byte_swap(context.state[3]);
        sha1_context.h4 = byte_swap(context.state[4]);
        sha1_context.Nl = static_cast<uint32_t>(context.length);
        sha1_context.Nh = static_cast<uint32_t>(context.length >> 32);
    } else {
        for (size_t i = 0; i < context.state.size(); ++i)
            sha256_context.h[i] = byte_swap(context.state[i]);
        sha256_context.Nl = static_cast<uint32_t>(context.length);
        sha256_context.Nh = static_cast<uint32_t>(context.length >> 32);
    }

    std::vector<uint8_t> chunk(std::min<size_t>(size, NPDRM_PACKAGE_HASH_TRANSFORM_CHUNK_SIZE));
    for (uint32_t processed = 0; processed < size;) {
        const uint32_t chunk_size = static_cast<uint32_t>(std::min<size_t>(chunk.size(), size - processed));
        const Address chunk_address = buffer.address() + processed;
        if (!read_guest_memory(mem, chunk_address, chunk.data(), chunk_size))
            return SCE_ERROR_ERRNO_EFAULT;

        // EVP cannot import the guest's intermediate SHA state.
        DISABLE_WARNING_BEGIN(4996, "-Wdeprecated-declarations")
        const int result = use_sha1
            ? SHA1_Update(&sha1_context, chunk.data(), chunk_size)
            : SHA256_Update(&sha256_context, chunk.data(), chunk_size);
        DISABLE_WARNING_END
        if (result != 1) {
            LOG_ERROR("_sceNpDrmPackageTransform: SHA{} block transform failed", use_sha1 ? 1 : 256);
            return SCE_ERROR_ERRNO_EINVAL;
        }
        processed += chunk_size;
    }

    if (use_sha1) {
        context.state[0] = byte_swap(sha1_context.h0);
        context.state[1] = byte_swap(sha1_context.h1);
        context.state[2] = byte_swap(sha1_context.h2);
        context.state[3] = byte_swap(sha1_context.h3);
        context.state[4] = byte_swap(sha1_context.h4);
    } else {
        for (size_t i = 0; i < context.state.size(); ++i)
            context.state[i] = byte_swap(sha256_context.h[i]);
    }
    context.length += added_bits;
    if (!write_guest_memory(mem, context_ptr.address(), &context, sizeof(context)))
        return SCE_ERROR_ERRNO_EFAULT;

    return 0;
}

struct NpDrmPackageRsaCrtMaterial {
    uint32_t primeP[32];
    uint32_t primeQ[32];
    uint32_t exponentP[32];
    uint32_t exponentQ[32];
    uint32_t coefficient[32];
};

/* RSA CRT key material the package signatures are made and unwrapped with. */
const struct NpDrmPackageRsaCrtMaterial gNpDrmPackageRetailRsaKey = {
    .primeP = {
        0x3f579c7d,
        0x30b2bf19,
        0x892f9ba8,
        0x1e66865d,
        0xd6d35fe6,
        0x9e5ac7b1,
        0x3db81ab2,
        0xc7464070,
        0xeeafad74,
        0x8dcfc5d7,
        0x98114a81,
        0xd39d3307,
        0xb3302cce,
        0xe46f0ab0,
        0xeae682bf,
        0xa5589fae,
        0x41d30e6e,
        0x8a0c87c0,
        0x775ca3a3,
        0x3fdac941,
        0x0d2baba8,
        0xfb5b56f5,
        0x3950fe55,
        0xeb352e9f,
        0x367c1790,
        0x09602465,
        0x20354a86,
        0x32835ea0,
        0xc1702c1b,
        0x82ae6a37,
        0x6b344543,
        0xa1878b98,
    },
    .primeQ = {
        0x9a39b74b,
        0xb3d19f49,
        0xacb223f8,
        0xdcaba78c,
        0xa468b436,
        0xcc05fcef,
        0x2df1e9c9,
        0x3af9636b,
        0xc775015e,
        0xa53fd614,
        0xe6ad550b,
        0x4c8ed511,
        0x47de1e49,
        0x02289d9b,
        0x821d09cb,
        0x8eb698e9,
        0xf0efc600,
        0x46dde9a0,
        0x39dff79c,
        0xcdc81121,
        0xcac8d205,
        0x5e0c791f,
        0x97354b08,
        0x1a37b49e,
        0x3af6ccb8,
        0x39c42728,
        0xc737ef7a,
        0xffec8640,
        0xd21188d9,
        0x325e4624,
        0x3cb832e4,
        0xcfb6363a,
    },
    .exponentP = {
        0x18354419,
        0x66e9b251,
        0x6b58cba6,
        0x888bca92,
        0xe9be829d,
        0xb3872052,
        0x43af5ff3,
        0x58faa811,
        0x9ca89ea3,
        0x7eaf511f,
        0xbd44d8c4,
        0x892b1398,
        0xe1b40483,
        0xb8cdff86,
        0xc88dde7c,
        0x72ac52cf,
        0xe69eab7b,
        0x10a8ee7a,
        0xfc318f60,
        0x5f3e0c12,
        0x7b0577d5,
        0x1819f868,
        0xf9db0e00,
        0x38a7db3b,
        0x0b1b2401,
        0x6a964000,
        0xdba24290,
        0x53a61e34,
        0x62ffbd82,
        0x27fd3b0f,
        0x3a4d941a,
        0x3018a60e,
    },
    .exponentQ = {
        0xd6e23661,
        0x8a87dc88,
        0x6db9ff31,
        0x8423b88a,
        0xf6d6d3e5,
        0x2d093f7f,
        0x17669fd4,
        0x491455bf,
        0x9277e3c2,
        0x62b4a813,
        0x854023e8,
        0x366d2fe3,
        0x79450abc,
        0x5472b9a1,
        0x368b816d,
        0x5be5122c,
        0xaf104840,
        0x2489edef,
        0xfbfc75c5,
        0x14dd6b21,
        0x3f4cf64d,
        0xdf9d9d27,
        0x6dc02e9d,
        0x108aedc4,
        0x02da88b8,
        0x6a87385c,
        0xfd7eb286,
        0xeadb844a,
        0x77e5ea83,
        0x633539f4,
        0x7bf91e01,
        0x0608d52a,
    },
    .coefficient = {
        0x055999a3,
        0x688a92a7,
        0xc4643009,
        0x236b4132,
        0xe552aa9a,
        0xc3ac9239,
        0x335ab621,
        0xc7f14d15,
        0x26d19dd8,
        0x960e3f77,
        0xf3da2cbb,
        0xbe105401,
        0x634386ec,
        0x7e066ee9,
        0x2da63b0a,
        0x8af713d4,
        0x80ef722e,
        0x138b1b3b,
        0xbdfc560f,
        0x303d1419,
        0x6529b0b4,
        0x54705e25,
        0x08bb2d2d,
        0x67a01b60,
        0x011d5b23,
        0x0e210a17,
        0x60cbf992,
        0x071095a4,
        0xd46e866c,
        0x02168696,
        0xee16c69c,
        0x406bf63e,
    },
};

const struct NpDrmPackageRsaCrtMaterial gNpDrmPackageDebugRsaKey = {
    .primeP = {
        0xe7f76073,
        0x40edb893,
        0x30797c74,
        0x5f5751ae,
        0xf053c3fb,
        0xdffe4048,
        0x21ce9669,
        0xedcf15e7,
        0x32a2652c,
        0xe77686ba,
        0xcc01203e,
        0xa6e57d55,
        0x2422c88c,
        0x5d179a2c,
        0x4be78cef,
        0xe215790e,
        0xe0e7b99f,
        0x2e16cdec,
        0x57814ca5,
        0x6d9877e9,
        0x5cb7d771,
        0x3eb44e4b,
        0xf551938c,
        0x2312ab5c,
        0x97653a01,
        0x9a68e2e6,
        0x35745037,
        0xf906a041,
        0xf02cf2c9,
        0x7e61d7ec,
        0x182f9d6d,
        0xa5728154,
    },
    .primeQ = {
        0xc5cb2ecb,
        0xc6e09c7a,
        0xafba52ae,
        0xfe268339,
        0x2439ec31,
        0x07663f8e,
        0x482ea463,
        0x5b7b7c89,
        0xfd7cd294,
        0x877ce6b3,
        0xdb7df56a,
        0x964f08e1,
        0x4713a301,
        0x3d8561a3,
        0xa7eb7930,
        0x92cd10ce,
        0xfe0f499c,
        0xf030941c,
        0x463d9157,
        0x6c37af1e,
        0x3c744da2,
        0xe2f62d5e,
        0x34841990,
        0x621ff088,
        0x1ab21eaa,
        0x797b7f08,
        0x35c06809,
        0xaf09f99d,
        0x2f9a02b1,
        0xf55b860b,
        0x99ba3f5a,
        0xd4b1af1f,
    },
    .exponentP = {
        0xb9a74c5d,
        0x08514215,
        0xa725a2a1,
        0x587c73a6,
        0x2f656377,
        0xdeb78917,
        0x4a85d53f,
        0xfdf6475f,
        0x3cd00a06,
        0x6d73606f,
        0xc09ab295,
        0x717dd35d,
        0x1a51e981,
        0x895b4249,
        0xa585741a,
        0xeaa4efc5,
        0xad8b77a8,
        0x2c4d3ab6,
        0xa2d67eca,
        0x697e7c38,
        0x7fcf0e2b,
        0x4ca60840,
        0x74342609,
        0xa4d1f909,
        0x5f9cb3bb,
        0x3c4e7572,
        0xe320fd33,
        0x874959cc,
        0x78605c04,
        0x5fe0a341,
        0x689a656c,
        0x4fe3d0eb,
    },
    .exponentQ = {
        0xac911e09,
        0x72be2533,
        0xbdd76c0c,
        0x1595dcda,
        0xd39614c9,
        0x8310d3a3,
        0x9475d9af,
        0x84d8e684,
        0xc28b220f,
        0x923262f3,
        0x8a3beddd,
        0x0a25fd2b,
        0x04323e61,
        0x02618498,
        0xdb338d7e,
        0x965524f1,
        0xdc1d39b0,
        0xdd308373,
        0xeea26df8,
        0x9cbef848,
        0x136a7f1c,
        0xdbe29459,
        0x69ee3dbc,
        0x4bf02bfe,
        0xc4eb2542,
        0x8c61f80a,
        0x5da59987,
        0xd0c07791,
        0x67660a06,
        0x905a908c,
        0x4e925b1c,
        0x5a502880,
    },
    .coefficient = {
        0xdeccca00,
        0x4fe35263,
        0xb0e3c45a,
        0x27da4a06,
        0x086b2847,
        0x846ebc5d,
        0xfd2d56d7,
        0x22a1abec,
        0x8878db19,
        0x3783fe4f,
        0xeaeab9dc,
        0x96f6bc51,
        0x1c2d8a76,
        0x4a15a8bb,
        0x4f1de956,
        0x60249035,
        0x28f7efa1,
        0x57794904,
        0xeec46ce6,
        0x6bbd309b,
        0xa4fb3bc3,
        0x9c646a7e,
        0xed0066ef,
        0x4e61a27e,
        0x38b4ce0b,
        0xd0d6a520,
        0x7383563e,
        0xb52ae1aa,
        0xc049758e,
        0x62daa510,
        0x0afe1c76,
        0x02532212,
    },
};

const struct NpDrmPackageRsaCrtMaterial gNpDrmPackageSigningRsaKey = {
    .primeP = {
        0x8dcdaa61,
        0xf5fbcf19,
        0xe1f677b6,
        0xa4e48589,
        0xc30864fe,
        0x03fa6dba,
        0x442afa44,
        0x71b320b1,
        0xbc407467,
        0x05f51b0f,
        0xc7c50f45,
        0x0c363896,
        0x1b0ecbe6,
        0x17059394,
        0x27a9b12c,
        0xadfff18f,
        0xbf6bb173,
        0x50caaaca,
        0xdb4b0d5b,
        0x134deb30,
        0xd46f0541,
        0x2f0c6b6a,
        0xbff814df,
        0x92764528,
        0x55091812,
        0x907c5184,
        0x52aceb08,
        0xdeb1ce9d,
        0x5e1aaee1,
        0xf079c46f,
        0xa2c6d2f0,
        0xb946286f,
    },
    .primeQ = {
        0x6c2be867,
        0x93602654,
        0x6b3c7839,
        0xdd36ef6b,
        0xb82c5968,
        0xcf12c3ad,
        0x3604e5f0,
        0xd4c75058,
        0xe134e684,
        0x5a8fec4c,
        0xd61b74d6,
        0x972d9c43,
        0x3752bfea,
        0xd0a226a4,
        0x42d62598,
        0xca37cf71,
        0x4ecd05be,
        0x4819d592,
        0xe5355194,
        0x4440a14e,
        0x0b365ab3,
        0x1bf6c350,
        0x12c09cb8,
        0x08cd8535,
        0xfbac4ec5,
        0x7e204da9,
        0x3047b17a,
        0x2c59d248,
        0xa4a5c447,
        0x27781d97,
        0xc186e807,
        0xc5df25ed,
    },
    .exponentP = {
        0x7abde8c1,
        0xd5c9570d,
        0x8441bb62,
        0x709cb06d,
        0xbe3e66d6,
        0x4e74e657,
        0xae139285,
        0xa167ba64,
        0xeb9e6090,
        0x0c54a864,
        0xef8b9c00,
        0x20be5c62,
        0x8fa4cb35,
        0x32106f72,
        0x3d138c41,
        0x07f79099,
        0x7db9bcf0,
        0x04d1ce20,
        0x02a82cbb,
        0x3c0a11df,
        0xe74ea7ef,
        0x7b58f6ca,
        0x5d3140b5,
        0xc6d83dc6,
        0x5fcad3e0,
        0x15e49af6,
        0x1a356988,
        0x19572c0e,
        0x1a4a3a41,
        0x6b746a15,
        0x075a459c,
        0x2c0fd55a,
    },
    .exponentQ = {
        0x063f8703,
        0x4fb16c3b,
        0x081191e7,
        0xdbbdab26,
        0x4be6eb17,
        0x524566b7,
        0x77841d2f,
        0xfca36ccd,
        0xe51fdfd4,
        0x22052a96,
        0xcff22d0a,
        0xfd0fcabc,
        0xf1a21cd8,
        0xef1a25a2,
        0x58c7de97,
        0xc2dcedd4,
        0x967758f2,
        0x9d549afe,
        0x03d9d0da,
        0x9173af29,
        0xe6e38857,
        0xda1e844a,
        0x62f4939f,
        0x3b343cc5,
        0x188e0963,
        0xaaa0a8ae,
        0xb945471a,
        0xda884771,
        0x106d1563,
        0x576f811a,
        0x42c0841b,
        0x4211e7bd,
    },
    .coefficient = {
        0x3832029e,
        0x791d676f,
        0xb856b832,
        0xc5481fe1,
        0x9fc016ef,
        0x958f72eb,
        0x94bec081,
        0x0d097f64,
        0x4f83226d,
        0xe67767b6,
        0xb37a0e68,
        0x29249a42,
        0xb61c6fab,
        0x9221fc43,
        0x6d7e191a,
        0x1c08f6ba,
        0x54f6b2a5,
        0x1d4a8aff,
        0x1c13eecc,
        0xd5de4a06,
        0xaa68b518,
        0x68ec0bd0,
        0x8d3bf191,
        0x04e17667,
        0xccc6470e,
        0xa4699f6a,
        0x18c7fccc,
        0xa27873b2,
        0xad777285,
        0xe6faa125,
        0xd68e4f4c,
        0x8359e4de,
    },
};

const struct NpDrmPackageRsaCrtMaterial gNpDrmPackageEncryptedKeyRsaKey = {
    .primeP = {
        0xfe8c4463,
        0xe49b3ae3,
        0xe0facabf,
        0x21a02003,
        0xbc6af94e,
        0xd0a57673,
        0xcd6a9399,
        0x33b2fe10,
        0xf2eebfb4,
        0xfe21e09f,
        0xe7814746,
        0xc3c94e89,
        0x662218eb,
        0x591c3584,
        0x7e008fdf,
        0x9a4aad54,
        0xf6f89383,
        0x981d2f74,
        0x11b801dc,
        0xceaa4dbc,
        0x9225619a,
        0x417c041f,
        0x714af590,
        0x84119161,
        0x9bca99a3,
        0x037b1dad,
        0xd89cc4a9,
        0x152064a2,
        0x985afd23,
        0x25c9d4fd,
        0xdfecb580,
        0xa275011f,
    },
    .primeQ = {
        0xf2d9262d,
        0xbd77a955,
        0x9e188525,
        0x1e71212c,
        0x949bb303,
        0x7d02e5fd,
        0x725f5763,
        0xa99f98be,
        0xea76f0a6,
        0x4a8ffd21,
        0x2b95161d,
        0x8cedf0c5,
        0x0219383a,
        0xcc48effb,
        0xbac9a0b6,
        0x0c397412,
        0xa005cd78,
        0x53ebb8ac,
        0x1bf43756,
        0x6dcc3fe3,
        0xb5d04391,
        0x43a7d686,
        0xfff98f16,
        0xfb7551a2,
        0x61fa73cc,
        0x488f356e,
        0x9fd4b73c,
        0x52604528,
        0xed408d8d,
        0x0c672075,
        0x796afc31,
        0xe4c75da5,
    },
    .exponentP = {
        0x1b36fcbd,
        0xdf14d08f,
        0xcf240028,
        0x07a5ccf5,
        0x750c85b4,
        0xbc8949cb,
        0xc6e86ca3,
        0x818d755f,
        0x9dea917c,
        0x6e2ecbd4,
        0x2e03e8a7,
        0x1b4cf008,
        0x52184ff0,
        0x5c87c381,
        0x0d8405a6,
        0x2f306c36,
        0x0f47df92,
        0xa42d3692,
        0x1bf19c78,
        0x2c4e2f38,
        0xb0f1dda4,
        0xf4a4b17d,
        0x07e26d64,
        0xe6708cd8,
        0x46d95df4,
        0xbc3f0093,
        0x64d3eaa5,
        0xf2efdef4,
        0x9ea0bc0f,
        0x3a5f12c0,
        0x6d88a03b,
        0xa1a8084c,
    },
    .exponentQ = {
        0xf8d58e8d,
        0x7c97e1b0,
        0x977bc7f5,
        0xc5afc624,
        0xea7d74bc,
        0xfed7c020,
        0x1e679ee4,
        0x3e25993d,
        0x657387a6,
        0x2ee9a30f,
        0xb23338b1,
        0xac8aab89,
        0x9bf18b8d,
        0xf54cee6d,
        0x8729223a,
        0x9668aaf4,
        0x570d7d74,
        0x8462bace,
        0x8893f907,
        0xf6acbcc6,
        0x59976865,
        0x056eddb6,
        0x55d4378d,
        0x73beb4a4,
        0x994f3cfc,
        0x7dca764a,
        0x933199e4,
        0x6db489f3,
        0xa13c7bce,
        0x4d6b4f49,
        0xf6cc3244,
        0x56f07064,
    },
    .coefficient = {
        0x44b67962,
        0xd73bfa61,
        0xcbeddfd6,
        0x94b7f614,
        0x7b0e1360,
        0xbdfef7c8,
        0xf987b1b8,
        0x6e0174fb,
        0x25da1983,
        0xc8ce8a0c,
        0x07525662,
        0xa92fce19,
        0xa41681bd,
        0x0386d786,
        0xa62b051a,
        0xa4c8121b,
        0x17e7d2dd,
        0x2c183f38,
        0x045680f5,
        0xc10304c7,
        0x6f5b08c0,
        0x83aed02c,
        0x3f690e9a,
        0x521abb5a,
        0x311c5fd2,
        0x65e942c3,
        0xa5fad6d1,
        0xeb759bcf,
        0x1bfe3d94,
        0x3ebd3f4e,
        0xb4f39cb9,
        0x93d10539,
    },
};

constexpr std::array<uint8_t, 16> NPDRM_PACKAGE_KEY_1 = {
    0x07, 0xF2, 0xC6, 0x82, 0x90, 0xB5, 0x0D, 0x2C,
    0x33, 0x81, 0x8D, 0x70, 0x9B, 0x60, 0xE6, 0x2B
};

constexpr std::array<uint32_t, 64> NPDRM_PSP_RSA_MODULUS = {
    0xb8519dd5, 0x43e51bbf, 0xde1c1acc, 0x2567107c, 0x45c7c4d0, 0x79f6b9d5, 0xaba75e88, 0xe16aade1,
    0xf1886c43, 0x4018b2cd, 0xaad4e6fb, 0xa659a662, 0x96565457, 0x7bd3c888, 0xa09dc290, 0x5a7194ae,
    0x8d379ad6, 0x63faa3ad, 0x85dc8913, 0xad0f0d09, 0x1137b3b2, 0x7fc7d832, 0xacbc234e, 0x8b909202,
    0xace8a719, 0x3d802bc5, 0x2b30a2e5, 0x0ebc22f4, 0xc1612d1a, 0x31c8e468, 0xa9da2e70, 0xe4afccb9,
    0x99c31ff7, 0xea1a0514, 0x0699257c, 0x625f5336, 0x4e5d43a1, 0x11718d4a, 0x72f9dd1a, 0xeffe5316,
    0xadcc7026, 0x75c060ad, 0xad97698e, 0x3f169b7e, 0x01392905, 0xaedd64b4, 0x8bbea8f6, 0x8ed6bf17,
    0xca51d0fb, 0x635ebffb, 0x39963987, 0xff06f69f, 0xa1f227b8, 0xc3720826, 0x5bfa8ef9, 0x476e7353,
    0xa5d6906f, 0x64c3ba43, 0x83e98f48, 0x395a2aad, 0xc9899919, 0xd4708d5f, 0x2e3b51a6, 0xbbdb6aa3
};

constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_FIXED_160_X = {
    0xe6, 0x79, 0x2e, 0x44, 0x6c, 0xeb, 0xa2, 0x7b, 0xca, 0xdf,
    0x37, 0x4b, 0x99, 0x50, 0x4f, 0xd8, 0xe8, 0x0a, 0xdf, 0xeb
};
constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_FIXED_160_Y = {
    0x3e, 0x66, 0xde, 0x73, 0xff, 0xe5, 0x8d, 0x32, 0x91, 0x22,
    0x1c, 0x65, 0x01, 0x8c, 0x03, 0x8d, 0x38, 0x22, 0xc3, 0xc9
};

constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_160_P = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00,
    0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_160_A = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00,
    0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfc
};
constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_160_B = {
    0xa6, 0x8b, 0xed, 0xc3, 0x34, 0x18, 0x02, 0x9c, 0x1d, 0x3c,
    0xe3, 0x3b, 0x9a, 0x32, 0x1f, 0xcc, 0xbb, 0x9e, 0x0f, 0x0b
};
constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_160_ORDER = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff,
    0xb5, 0xae, 0x3c, 0x52, 0x3e, 0x63, 0x94, 0x4f, 0x21, 0x27
};
constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_160_GX = {
    0x12, 0x8e, 0xc4, 0x25, 0x64, 0x87, 0xfd, 0x8f, 0xdf, 0x64,
    0xe2, 0x43, 0x7b, 0xc0, 0xa1, 0xf6, 0xd5, 0xaf, 0xde, 0x2c
};
constexpr std::array<uint8_t, 20> NPDRM_GCAUTH_160_GY = {
    0x59, 0x58, 0x55, 0x7e, 0xb1, 0xdb, 0x00, 0x12, 0x60, 0x42,
    0x55, 0x24, 0xdb, 0xc3, 0x79, 0xd5, 0xac, 0x5f, 0x4a, 0xdf
};

enum class NpDrmPackageSignatureType {
    debug,
    psp,
    unsupported
};

struct NpDrmPackageContext {
    PkgCryptoContext crypto;
    NpDrmPackageSignatureType signature_type = NpDrmPackageSignatureType::unsupported;
};

struct NpDrmPackageUnwrapContext {
    const NpDrmPackageRsaCrtMaterial *unwrap_key = nullptr;
    const NpDrmPackageRsaCrtMaterial *sign_key = nullptr;
    std::array<uint8_t, NPDRM_PACKAGE_CONTENT_ID_SIZE> content_id{};
};

std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> make_npdrm_psp_public_key() {
    std::array<uint8_t, 256> modulus_little_endian{};
    for (size_t i = 0; i < NPDRM_PSP_RSA_MODULUS.size(); ++i) {
        for (size_t byte = 0; byte < sizeof(uint32_t); ++byte)
            modulus_little_endian[i * sizeof(uint32_t) + byte] = static_cast<uint8_t>(NPDRM_PSP_RSA_MODULUS[i] >> (byte * 8));
    }

    std::unique_ptr<BIGNUM, decltype(&BN_free)> modulus(
        BN_lebin2bn(modulus_little_endian.data(), static_cast<int>(modulus_little_endian.size()), nullptr), BN_free);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> exponent(BN_new(), BN_free);
    std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr), EVP_PKEY_CTX_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
    if (!modulus || BN_num_bits(modulus.get()) != 2048 || !BN_is_odd(modulus.get())
        || !exponent || !builder || !context || BN_set_word(exponent.get(), 65537) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, modulus.get()) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, exponent.get()) != 1
        || EVP_PKEY_fromdata_init(context.get()) != 1)
        return key;

    std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    EVP_PKEY *raw_key = nullptr;
    if (!params || EVP_PKEY_fromdata(context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        return key;
    key.reset(raw_key);
    return key;
}

bool verify_npdrm_psp_rsa_signature(std::span<const uint8_t, 256> signature, std::span<const uint8_t, 20> digest) {
    auto key = make_npdrm_psp_public_key();
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        key ? EVP_PKEY_CTX_new(key.get(), nullptr) : nullptr, EVP_PKEY_CTX_free);
    return context
        && EVP_PKEY_verify_init(context.get()) == 1
        && EVP_PKEY_CTX_set_rsa_padding(context.get(), RSA_PKCS1_PADDING) == 1
        && EVP_PKEY_CTX_set_signature_md(context.get(), EVP_sha1()) == 1
        && EVP_PKEY_verify(context.get(), signature.data(), signature.size(), digest.data(), digest.size()) == 1;
}

std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> make_npdrm_unwrap_private_key(
    const NpDrmPackageRsaCrtMaterial &material) {
    using Bn = std::unique_ptr<BIGNUM, decltype(&BN_clear_free)>;
    std::array<uint8_t, 128> prime_p_bytes{};
    std::array<uint8_t, 128> prime_q_bytes{};
    const auto limbs_to_bytes = [](const uint32_t (&limbs)[32], std::array<uint8_t, 128> &bytes) {
        for (size_t i = 0; i < 32; ++i) {
            for (size_t byte = 0; byte < sizeof(uint32_t); ++byte)
                bytes[i * sizeof(uint32_t) + byte] = static_cast<uint8_t>(limbs[i] >> (byte * 8));
        }
    };
    limbs_to_bytes(material.primeP, prime_p_bytes);
    limbs_to_bytes(material.primeQ, prime_q_bytes);

    Bn prime_p(BN_lebin2bn(prime_p_bytes.data(), static_cast<int>(prime_p_bytes.size()), nullptr), BN_clear_free);
    Bn prime_q(BN_lebin2bn(prime_q_bytes.data(), static_cast<int>(prime_q_bytes.size()), nullptr), BN_clear_free);
    OPENSSL_cleanse(prime_p_bytes.data(), prime_p_bytes.size());
    OPENSSL_cleanse(prime_q_bytes.data(), prime_q_bytes.size());
    Bn modulus(BN_new(), BN_clear_free);
    Bn exponent(BN_new(), BN_clear_free);
    Bn prime_p_minus_one(prime_p ? BN_dup(prime_p.get()) : nullptr, BN_clear_free);
    Bn prime_q_minus_one(prime_q ? BN_dup(prime_q.get()) : nullptr, BN_clear_free);
    Bn gcd(BN_new(), BN_clear_free);
    Bn quotient(BN_new(), BN_clear_free);
    Bn lambda(BN_new(), BN_clear_free);
    std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> bn_context(BN_CTX_new(), BN_CTX_free);
    if (!prime_p || !prime_q || !modulus || !exponent || !prime_p_minus_one || !prime_q_minus_one
        || !gcd || !quotient || !lambda || !bn_context
        || BN_num_bits(prime_p.get()) != 1024 || BN_num_bits(prime_q.get()) != 1024
        || BN_mul(modulus.get(), prime_p.get(), prime_q.get(), bn_context.get()) != 1
        || BN_num_bits(modulus.get()) != 2048
        || BN_set_word(exponent.get(), 65537) != 1
        || BN_sub_word(prime_p_minus_one.get(), 1) != 1
        || BN_sub_word(prime_q_minus_one.get(), 1) != 1
        || BN_gcd(gcd.get(), prime_p_minus_one.get(), prime_q_minus_one.get(), bn_context.get()) != 1
        || BN_div(quotient.get(), nullptr, prime_p_minus_one.get(), gcd.get(), bn_context.get()) != 1
        || BN_mul(lambda.get(), quotient.get(), prime_q_minus_one.get(), bn_context.get()) != 1)
        return { nullptr, EVP_PKEY_free };

    Bn private_exponent(BN_mod_inverse(nullptr, exponent.get(), lambda.get(), bn_context.get()), BN_clear_free);
    std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> import_context(
        EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr), EVP_PKEY_CTX_free);
    if (!private_exponent || !builder || !import_context
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, modulus.get()) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, exponent.get()) != 1
        || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_D, private_exponent.get()) != 1
        || EVP_PKEY_fromdata_init(import_context.get()) != 1)
        return { nullptr, EVP_PKEY_free };

    std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    EVP_PKEY *raw_key = nullptr;
    if (!params)
        return { nullptr, EVP_PKEY_free };
    if (EVP_PKEY_fromdata(import_context.get(), &raw_key, EVP_PKEY_KEYPAIR, params.get()) != 1) {
        EVP_PKEY_free(raw_key);
        return { nullptr, EVP_PKEY_free };
    }
    return { raw_key, EVP_PKEY_free };
}

bool decrypt_npdrm_wrapped_key(const NpDrmPackageRsaCrtMaterial &material,
    std::span<const uint8_t, NPDRM_PACKAGE_RSA_BLOCK_SIZE> ciphertext,
    std::array<uint8_t, NPDRM_PACKAGE_UNWRAPPED_KEY_SIZE> &plaintext) {
    auto key = make_npdrm_unwrap_private_key(material);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        key ? EVP_PKEY_CTX_new(key.get(), nullptr) : nullptr, EVP_PKEY_CTX_free);
    size_t plaintext_size = plaintext.size();
    return context
        && EVP_PKEY_decrypt_init(context.get()) == 1
        && EVP_PKEY_CTX_set_rsa_padding(context.get(), RSA_PKCS1_PADDING) == 1
        && EVP_PKEY_decrypt(context.get(), plaintext.data(), &plaintext_size,
               ciphertext.data(), ciphertext.size())
        == 1
        && plaintext_size == plaintext.size();
}

bool sign_npdrm_package_license(SceNpDrmLicense &license, const NpDrmPackageRsaCrtMaterial &material) {
    std::array<uint8_t, 32> digest{};
    if (!SHA256(reinterpret_cast<const uint8_t *>(&license), 256, digest.data()))
        return false;

    auto key = make_npdrm_unwrap_private_key(material);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        key ? EVP_PKEY_CTX_new(key.get(), nullptr) : nullptr, EVP_PKEY_CTX_free);
    size_t signature_size = sizeof(license.rsa_signature);
    const bool signed_ok = context
        && EVP_PKEY_sign_init(context.get()) == 1
        && EVP_PKEY_CTX_set_rsa_padding(context.get(), RSA_PKCS1_PADDING) == 1
        && EVP_PKEY_CTX_set_signature_md(context.get(), EVP_sha256()) == 1
        && EVP_PKEY_sign(context.get(), reinterpret_cast<unsigned char *>(license.rsa_signature), &signature_size,
               digest.data(), digest.size())
            == 1
        && signature_size == sizeof(license.rsa_signature);
    OPENSSL_cleanse(digest.data(), digest.size());
    return signed_ok;
}

bool verify_npdrm_gc_auth_signature_160(std::span<const uint8_t, 40> signature, std::span<const uint8_t, 20> digest) {
    using Bn = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
    using EcPoint = std::unique_ptr<EC_POINT, decltype(&EC_POINT_free)>;

    std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> context(BN_CTX_new(), BN_CTX_free);
    auto make_bn = [](const std::array<uint8_t, 20> &bytes) {
        return Bn(BN_bin2bn(bytes.data(), static_cast<int>(bytes.size()), nullptr), BN_free);
    };
    auto make_bn_from = [](const uint8_t *bytes) {
        return Bn(BN_bin2bn(bytes, 20, nullptr), BN_free);
    };
    Bn prime = make_bn(NPDRM_GCAUTH_160_P);
    Bn curve_a = make_bn(NPDRM_GCAUTH_160_A);
    Bn curve_b = make_bn(NPDRM_GCAUTH_160_B);
    Bn order = make_bn(NPDRM_GCAUTH_160_ORDER);
    Bn generator_x = make_bn(NPDRM_GCAUTH_160_GX);
    Bn generator_y = make_bn(NPDRM_GCAUTH_160_GY);
    Bn public_x = make_bn(NPDRM_GCAUTH_FIXED_160_X);
    Bn public_y = make_bn(NPDRM_GCAUTH_FIXED_160_Y);
    Bn r = make_bn_from(signature.data());
    Bn s = make_bn_from(signature.data() + 20);
    Bn hash = make_bn_from(digest.data());
    Bn cofactor(BN_new(), BN_free);
    Bn inverse(nullptr, BN_free);
    Bn u1(BN_new(), BN_free);
    Bn u2(BN_new(), BN_free);
    Bn x(BN_new(), BN_free);
    Bn y(BN_new(), BN_free);
    if (!context || !prime || !curve_a || !curve_b || !order || !generator_x || !generator_y
        || !public_x || !public_y || !r || !s || !hash || !cofactor || !u1 || !u2 || !x || !y
        || BN_is_zero(r.get()) || BN_is_negative(r.get()) || BN_cmp(r.get(), order.get()) >= 0
        || BN_is_zero(s.get()) || BN_is_negative(s.get()) || BN_cmp(s.get(), order.get()) >= 0
        || BN_one(cofactor.get()) != 1 || BN_nnmod(hash.get(), hash.get(), order.get(), context.get()) != 1)
        return false;

    std::unique_ptr<EC_GROUP, decltype(&EC_GROUP_free)> group(
        EC_GROUP_new_curve_GFp(prime.get(), curve_a.get(), curve_b.get(), context.get()), EC_GROUP_free);
    if (!group)
        return false;
    EcPoint generator(EC_POINT_new(group.get()), EC_POINT_free);
    EcPoint public_key(EC_POINT_new(group.get()), EC_POINT_free);
    EcPoint result(EC_POINT_new(group.get()), EC_POINT_free);
    if (!generator || !public_key || !result
        || EC_POINT_set_affine_coordinates(group.get(), generator.get(), generator_x.get(), generator_y.get(), context.get()) != 1
        || EC_GROUP_set_generator(group.get(), generator.get(), order.get(), cofactor.get()) != 1
        || EC_POINT_set_affine_coordinates(group.get(), public_key.get(), public_x.get(), public_y.get(), context.get()) != 1
        || EC_POINT_is_on_curve(group.get(), public_key.get(), context.get()) != 1)
        return false;

    inverse.reset(BN_mod_inverse(nullptr, s.get(), order.get(), context.get()));
    if (!inverse || BN_mod_mul(u1.get(), hash.get(), inverse.get(), order.get(), context.get()) != 1
        || BN_mod_mul(u2.get(), r.get(), inverse.get(), order.get(), context.get()) != 1
        || EC_POINT_mul(group.get(), result.get(), u1.get(), public_key.get(), u2.get(), context.get()) != 1
        || EC_POINT_is_at_infinity(group.get(), result.get()) == 1
        || EC_POINT_get_affine_coordinates(group.get(), result.get(), x.get(), y.get(), context.get()) != 1
        || BN_nnmod(x.get(), x.get(), order.get(), context.get()) != 1)
        return false;
    return BN_cmp(x.get(), r.get()) == 0;
}

static_assert(sizeof(PkgHeader) == 0xC0);
static_assert(sizeof(PkgExtHeader) == 0x40);

int32_t validate_npdrm_package_header(const PkgHeader &header, const PkgExtHeader &extended_header) {
    const uint32_t revision = byte_swap(static_cast<uint32_t>(header.revision)
        | (static_cast<uint32_t>(header.type) << 16));
    const uint32_t version = revision & 0x3FFFFFFF;
    const uint32_t metadata_offset = byte_swap(header.info_offset);
    const uint32_t metadata_count = byte_swap(header.info_count);
    const uint32_t metadata_size = byte_swap(header.header_size);
    const uint64_t total_size = byte_swap(header.total_size);
    const uint64_t data_offset = byte_swap(header.data_offset);
    const uint64_t package_data_size = byte_swap(header.data_size);
    const uint32_t extended_data_size = byte_swap(extended_header.data_size);
    const uint32_t extended_header_size = byte_swap(extended_header.header_size);
    const uint32_t main_header_hmac_offset = byte_swap(extended_header.data_offset);
    const uint32_t metadata_hmac_offset = byte_swap(extended_header.data_type);
    const uint64_t tail_offset = byte_swap(extended_header.pkg_data_size);
    const uint32_t key_id = byte_swap(extended_header.data_type2);
    const uint32_t key_type = key_id & 7;
    const uint32_t full_header_hmac_offset = byte_swap(extended_header.unknown_02);

    if (byte_swap(header.magic) != 0x7F504B47 || version == 0 || version > 2
        || (revision & 0xC0000000) == 0xC0000000 || metadata_offset <= 191
        || metadata_size < 64 || metadata_size - 64 > NPDRM_PACKAGE_CHECK_SIZE
        || static_cast<uint64_t>(metadata_size - 64) < 8ULL * metadata_count)
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER);

    const uint64_t metadata_end = static_cast<uint64_t>(metadata_offset) + metadata_size;
    if (metadata_end > std::numeric_limits<uint32_t>::max())
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER);
    if (version == 1) {
        if (data_offset == metadata_end) {
            if (total_size >= metadata_end + 96ULL + package_data_size)
                return package_error_result(SCE_NPDRM_PACKAGE_ERROR_UNSUPPORTED_PACKAGE);
            return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER);
        }
        if (metadata_end >= data_offset)
            return package_error_result(SCE_NPDRM_PACKAGE_ERROR_UNSUPPORTED_PACKAGE);
    }

    if (byte_swap(extended_header.magic) != 0x7F657874
        || extended_data_size < 384 || extended_data_size > NPDRM_PACKAGE_CHECK_SIZE
        || extended_header_size > NPDRM_PACKAGE_CHECK_SIZE
        || main_header_hmac_offset > NPDRM_PACKAGE_CHECK_SIZE
        || main_header_hmac_offset != extended_header_size + 192
        || static_cast<uint64_t>(metadata_offset) < static_cast<uint64_t>(main_header_hmac_offset) + extended_data_size
        || metadata_end != metadata_hmac_offset
        || data_offset < metadata_end + extended_data_size
        || total_size < static_cast<uint64_t>(extended_data_size) + 32 + tail_offset
        || static_cast<uint64_t>(main_header_hmac_offset) + 384 > NPDRM_PACKAGE_CHECK_SIZE)
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER);

    const uint64_t signature_offset = full_header_hmac_offset != 0
        ? full_header_hmac_offset
        : metadata_hmac_offset;
    if (signature_offset + extended_data_size > NPDRM_PACKAGE_CHECK_SIZE)
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER);

    if (key_type < 1 || key_type > 4)
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_KEY_ID);
    if ((revision & 0x80000000) != 0
        && (((key_id & 0x10000000) != 0) != ((key_id & 7) == 3)
            || ((key_id & 0x08000000) != 0) != ((key_id & 7) == 4)))
        return package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_HEADER);

    return 0;
}

struct NpDrmPackageDecryptOpt {
    int64_t offset;
    uint32_t identifier;
    uint32_t padding;
};

static_assert(sizeof(NpDrmPackageDecryptOpt) == 16);

struct NpDrmPackageState {
    std::mutex mutex;
    std::unordered_map<const MemState *, std::array<std::optional<NpDrmPackageContext>, NPDRM_PACKAGE_CONTEXT_COUNT>> process_contexts;
    std::unordered_map<const MemState *, NpDrmPackageUnwrapContext> unwrap_contexts;
};

LIBRARY_INIT(SceNpDrm) {
    emuenv.kernel.obj_store.create<NpDrmPackageState>();
}

NpDrmPackageState *get_package_process_state(EmuEnvState &emuenv) {
    return emuenv.kernel.obj_store.get<NpDrmPackageState>();
}

namespace npdrm_package {
void release_process_state(ObjectStore &obj_store, MemState &mem) {
    auto *state = obj_store.get<NpDrmPackageState>();
    if (!state)
        return;
    const std::lock_guard lock(state->mutex);
    state->process_contexts.erase(&mem);
    state->unwrap_contexts.erase(&mem);
}
} // namespace npdrm_package

EXPORT(int, _sceNpDrmPackageCheck, Ptr<const uint8_t> buffer, uint32_t size, Ptr<const uint8_t> digest, uint32_t identifier) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu) {
        LOG_ERROR("{}: no per-process package state for thread {}", export_name, thread_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    MemState *mem = &caller->cpu->mem;
    const auto state = get_package_process_state(emuenv);
    if (!state) {
        LOG_ERROR("{}: no per-process package state for thread {}", export_name, thread_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    if (!buffer)
        return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT));

    const bool initialize_context = (identifier & NPDRM_PACKAGE_CONTEXT_FLAG) != 0;
    const bool finalize_signature = (identifier & NPDRM_PACKAGE_FINALIZE_FLAG) != 0 || static_cast<bool>(digest);
    const uint32_t context_id = identifier & 0xFF;
    if ((initialize_context || finalize_signature) && context_id >= NPDRM_PACKAGE_CONTEXT_COUNT) {
        LOG_ERROR("{}: invalid package-check context id {} (identifier={})",
            export_name, context_id, log_hex(identifier));
        return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_CONTEXT_ID));
    }
    if (finalize_signature) {
        if (!digest)
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_RIF_SIGNATURE_FAILED));

        std::optional<NpDrmPackageContext> package_context;
        {
            const std::lock_guard lock(state->mutex);
            const auto process = state->process_contexts.find(mem);
            if (process != state->process_contexts.end())
                package_context = process->second[context_id];
        }

        int32_t result = 0;
        if (!package_context) {
            result = package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT);
        } else if (package_context->signature_type == NpDrmPackageSignatureType::unsupported) {
            LOG_ERROR("{}: package signature type is unsupported (context={})", export_name, context_id);
            result = SCE_ERROR_ERRNO_ENOSYS;
        } else {
            std::array<uint8_t, 32> copied_digest{};
            if (!read_guest_memory(*mem, digest.address(), copied_digest.data(), static_cast<uint32_t>(copied_digest.size()))) {
                LOG_ERROR("{}: cannot read package signature digest at {}", export_name, log_hex(digest.address()));
                result = SCE_ERROR_ERRNO_EFAULT;
            } else if (package_context->signature_type == NpDrmPackageSignatureType::debug) {
                std::array<uint8_t, 20> signature{};
                if (size != signature.size()) {
                    result = package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_SIGNATURE);
                } else if (!read_guest_memory(*mem, buffer.address(), signature.data(), static_cast<uint32_t>(signature.size()))) {
                    LOG_ERROR("{}: cannot read debug package signature at {}", export_name, log_hex(buffer.address()));
                    result = SCE_ERROR_ERRNO_EFAULT;
                } else if (!std::equal(signature.begin(), signature.end(), copied_digest.begin())) {
                    result = package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_SIGNATURE);
                }
            } else {
                std::array<uint8_t, 384> signature{};
                if (size != signature.size()) {
                    result = package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_SIGNATURE);
                } else if (!read_guest_memory(*mem, buffer.address(), signature.data(), static_cast<uint32_t>(signature.size()))) {
                    LOG_ERROR("{}: cannot read PSP package signature at {}", export_name, log_hex(buffer.address()));
                    result = SCE_ERROR_ERRNO_EFAULT;
                } else {
                    const bool gc_auth_valid = verify_npdrm_gc_auth_signature_160(
                        std::span<const uint8_t, 40>(signature.data() + 256, 40),
                        std::span<const uint8_t, 20>(copied_digest.data(), 20));
                    const bool rsa_valid = verify_npdrm_psp_rsa_signature(
                        std::span<const uint8_t, 256>(signature.data(), 256),
                        std::span<const uint8_t, 20>(copied_digest.data(), 20));
                    if (!gc_auth_valid || !rsa_valid) {
                        LOG_ERROR("{}: PSP signature components failed (GCAuth={}, RSA={})",
                            export_name, gc_auth_valid, rsa_valid);
                        result = package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_SIGNATURE);
                    }
                }
            }
        }

        {
            const std::lock_guard lock(state->mutex);
            const auto process = state->process_contexts.find(mem);
            if (process != state->process_contexts.end())
                process->second[context_id].reset();
        }
        if (result != 0) {
            LOG_ERROR("{}: package signature verification failed (context={}, size={}, result={})",
                export_name, context_id, log_hex(size), log_hex(static_cast<uint32_t>(result)));
            return RET_ERROR(result);
        }
        return 0;
    }
    if (size < NPDRM_PACKAGE_CHECK_SIZE) {
        LOG_ERROR("{}: package header buffer is too small (size={}, required={})",
            export_name, log_hex(size), log_hex(NPDRM_PACKAGE_CHECK_SIZE));
        return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_BUFFER_TOO_SMALL));
    }
    std::vector<uint8_t> header_bytes(NPDRM_PACKAGE_CHECK_SIZE);
    if (!read_guest_memory(*mem, buffer.address(), header_bytes.data(), static_cast<uint32_t>(header_bytes.size()))) {
        LOG_ERROR("{}: cannot read package header at {} (size={})",
            export_name, log_hex(buffer.address()), log_hex(header_bytes.size()));
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    }

    PkgHeader package_header{};
    PkgExtHeader extended_header{};
    std::memcpy(&package_header, header_bytes.data(), sizeof(package_header));
    std::memcpy(&extended_header, header_bytes.data() + sizeof(package_header), sizeof(extended_header));
    const int32_t validation_result = validate_npdrm_package_header(package_header, extended_header);
    if (validation_result != 0) {
        if (validation_result == package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_KEY_ID)) {
            const uint32_t key_id = byte_swap(extended_header.data_type2);
            LOG_ERROR("{}: invalid package keyId={} (key type {})", export_name,
                log_hex(key_id), key_id & 7);
        }
        LOG_ERROR("{}: package header validation failed with {}", export_name, log_hex(static_cast<uint32_t>(validation_result)));
        return RET_ERROR(validation_result);
    }

    const uint32_t revision = byte_swap(static_cast<uint32_t>(package_header.revision)
        | (static_cast<uint32_t>(package_header.type) << 16));
    const uint32_t key_id = byte_swap(extended_header.data_type2);
    const auto signature_type = (revision & 0x80000000) == 0
        ? NpDrmPackageSignatureType::debug
        : ((key_id & 0x18000000) == 0 ? NpDrmPackageSignatureType::psp : NpDrmPackageSignatureType::unsupported);
    std::optional<NpDrmPackageUnwrapContext> pending_unwrap_context;
    if ((identifier & NPDRM_PACKAGE_UNWRAP_FLAG) != 0) {
        NpDrmPackageUnwrapContext unwrap_context{};
        unwrap_context.unwrap_key = (revision & 0x80000000) != 0
            ? &gNpDrmPackageRetailRsaKey
            : &gNpDrmPackageDebugRsaKey;
        unwrap_context.sign_key = &gNpDrmPackageSigningRsaKey;
        std::copy(std::begin(package_header.content_id), std::end(package_header.content_id), unwrap_context.content_id.begin());
        pending_unwrap_context = unwrap_context;
    }

    if (!initialize_context) {
        LOG_WARN_ONCE("{}: accepting structurally valid NPDRM package headers without signature verification", export_name);
        if (pending_unwrap_context) {
            const std::lock_guard lock(state->mutex);
            state->unwrap_contexts[mem] = *pending_unwrap_context;
        }
        return 0;
    }

    const uint32_t key_type = byte_swap(extended_header.data_type2) & 7;
    PkgCryptoContext crypto_context{};
    if (key_type == 1) {
        crypto_context.key = NPDRM_PACKAGE_KEY_1;
        std::copy(std::begin(package_header.pkg_data_iv), std::end(package_header.pkg_data_iv), crypto_context.initial_vector.begin());
    } else if (!init_pkg_crypto_context(crypto_context, package_header.pkg_data_iv, key_type)) {
        LOG_ERROR("{}: unsupported package crypto key type {}", export_name, key_type);
        return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_KEY_ID));
    }

    {
        const std::lock_guard lock(state->mutex);
        state->process_contexts[mem][context_id] = NpDrmPackageContext{ crypto_context, signature_type };
        if (pending_unwrap_context)
            state->unwrap_contexts[mem] = *pending_unwrap_context;
    }

    return 0;
}

EXPORT(int, _sceNpDrmPackageDecrypt, Ptr<uint8_t> buffer, uint32_t size, Ptr<const NpDrmPackageDecryptOpt> options) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu) {
        LOG_ERROR("{}: no per-process package state for thread {}", export_name, thread_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    MemState *mem = &caller->cpu->mem;
    const auto state = get_package_process_state(emuenv);
    if (!state) {
        LOG_ERROR("{}: no per-process package state for thread {}", export_name, thread_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    if (!buffer || !size || !options) {
        LOG_ERROR("{}: invalid package-decrypt arguments (buffer={}, size={}, options={})",
            export_name, log_hex(buffer.address()), log_hex(size), log_hex(options.address()));
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }

    NpDrmPackageDecryptOpt copied_options{};
    if (!read_guest_memory(*mem, options.address(), &copied_options, sizeof(copied_options))) {
        LOG_ERROR("{}: cannot read package-decrypt options at {}", export_name, log_hex(options.address()));
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    }
    if (static_cast<uint64_t>(buffer.address()) + size > (uint64_t{ 1 } << 32)) {
        LOG_ERROR("{}: package-decrypt buffer range overflows (buffer={}, size={})",
            export_name, log_hex(buffer.address()), log_hex(size));
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    }
    if ((copied_options.identifier & NPDRM_PACKAGE_DECRYPT_UNWRAP_FLAG) != 0) {
        std::optional<NpDrmPackageUnwrapContext> unwrap_context;
        {
            const std::lock_guard lock(state->mutex);
            const auto context = state->unwrap_contexts.find(mem);
            if (context != state->unwrap_contexts.end() && context->second.unwrap_key) {
                unwrap_context = context->second;
                context->second.unwrap_key = nullptr;
                if (!context->second.sign_key)
                    state->unwrap_contexts.erase(context);
            }
        }
        if (!unwrap_context || !unwrap_context->unwrap_key) {
            LOG_ERROR("{}: no package unwrap context is available (identifier={})",
                export_name, log_hex(copied_options.identifier));
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT));
        }
        if (size != NPDRM_PACKAGE_RSA_BLOCK_SIZE) {
            LOG_ERROR("{}: wrapped package key has invalid size {} (expected {}, identifier={})",
                export_name, log_hex(size), log_hex(NPDRM_PACKAGE_RSA_BLOCK_SIZE), log_hex(copied_options.identifier));
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT));
        }

        std::array<uint8_t, NPDRM_PACKAGE_RSA_BLOCK_SIZE> ciphertext{};
        if (!read_guest_memory(*mem, buffer.address(), ciphertext.data(), static_cast<uint32_t>(ciphertext.size()))) {
            LOG_ERROR("{}: cannot read wrapped package key at {}", export_name, log_hex(buffer.address()));
            return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
        }
        std::array<uint8_t, NPDRM_PACKAGE_UNWRAPPED_KEY_SIZE> unwrapped_key{};
        if (!decrypt_npdrm_wrapped_key(*unwrap_context->unwrap_key,
                std::span<const uint8_t, NPDRM_PACKAGE_RSA_BLOCK_SIZE>(ciphertext), unwrapped_key)) {
            OPENSSL_cleanse(unwrapped_key.data(), unwrapped_key.size());
            LOG_ERROR("{}: wrapped package key RSA decryption failed", export_name);
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_KEY_DECRYPT_FAILED));
        }
        if (CRYPTO_memcmp(unwrapped_key.data() + NPDRM_PACKAGE_UNWRAPPED_KEY_MATERIAL_SIZE,
                unwrap_context->content_id.data(), NPDRM_PACKAGE_CONTENT_ID_SIZE)
            != 0) {
            OPENSSL_cleanse(unwrapped_key.data(), unwrapped_key.size());
            LOG_ERROR("{}: unwrapped package key content ID does not match the checked header", export_name);
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_CONTENT_ID_MISMATCH));
        }
        if (!write_guest_memory(*mem, buffer.address(), unwrapped_key.data(),
                static_cast<uint32_t>(NPDRM_PACKAGE_UNWRAPPED_KEY_MATERIAL_SIZE))) {
            OPENSSL_cleanse(unwrapped_key.data(), unwrapped_key.size());
            LOG_ERROR("{}: cannot write unwrapped package key at {}", export_name, log_hex(buffer.address()));
            return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
        }
        OPENSSL_cleanse(unwrapped_key.data(), unwrapped_key.size());
        return 0;
    }

    if ((copied_options.identifier & NPDRM_PACKAGE_DECRYPT_SIGN_FLAG) != 0) {
        std::optional<NpDrmPackageUnwrapContext> sign_context;
        {
            const std::lock_guard lock(state->mutex);
            const auto context = state->unwrap_contexts.find(mem);
            if (context != state->unwrap_contexts.end() && context->second.sign_key) {
                sign_context = context->second;
                context->second.sign_key = nullptr;
                if (!context->second.unwrap_key)
                    state->unwrap_contexts.erase(context);
            }
        }
        if (!sign_context || !sign_context->sign_key) {
            LOG_ERROR("{}: no package signing context is available (identifier={})",
                export_name, log_hex(copied_options.identifier));
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT));
        }
        if (size != sizeof(SceNpDrmLicense)) {
            LOG_ERROR("{}: package license has invalid size {} (expected {}, identifier={})",
                export_name, log_hex(size), log_hex(sizeof(SceNpDrmLicense)), log_hex(copied_options.identifier));
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_INVALID_ARGUMENT));
        }

        SceNpDrmLicense license{};
        if (!read_guest_memory(*mem, buffer.address(), &license, sizeof(license))) {
            OPENSSL_cleanse(&license, sizeof(license));
            LOG_ERROR("{}: cannot read package license at {}", export_name, log_hex(buffer.address()));
            return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
        }
        license.version = 0xFFFF;
        license.version_flags = 0x100;
        license.license_type = 0x100;
        license.license_flags = 0;
        license.account_id = 0;
        std::copy(sign_context->content_id.begin(), sign_context->content_id.end(), std::begin(license.content_id));
        std::memset(license.key_table, 0, sizeof(license.key_table));
        std::memset(license.key1, 0, sizeof(license.key1));
        std::memset(license.ecdsa_signature, 0, sizeof(license.ecdsa_signature));
        std::memset(license.key2, 0, sizeof(license.key2));
        std::memset(license.open_psid, 0, sizeof(license.open_psid));
        std::memset(license.reserved2, 0, sizeof(license.reserved2));
        std::memset(license.cmd56_handshake_part, 0, sizeof(license.cmd56_handshake_part));
        license.debug_upgradable = 0;
        license.reserved3 = 0;
        if (!sign_npdrm_package_license(license, *sign_context->sign_key)) {
            OPENSSL_cleanse(&license, sizeof(license));
            LOG_ERROR("{}: package RIF signature generation failed", export_name);
            return RET_ERROR(package_error_result(SCE_NPDRM_PACKAGE_ERROR_RIF_SIGNATURE_FAILED));
        }
        if (!write_guest_memory(*mem, buffer.address(), &license, sizeof(license))) {
            OPENSSL_cleanse(&license, sizeof(license));
            LOG_ERROR("{}: cannot write signed package license at {}", export_name, log_hex(buffer.address()));
            return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
        }
        OPENSSL_cleanse(&license, sizeof(license));
        return 0;
    }

    const uint32_t context_id = copied_options.identifier & 0xFF;
    if (context_id >= NPDRM_PACKAGE_CONTEXT_COUNT) {
        LOG_ERROR("{}: invalid package-decrypt context {} (identifier={})",
            export_name, context_id, log_hex(copied_options.identifier));
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }

    std::optional<NpDrmPackageContext> package_context;
    {
        const std::lock_guard lock(state->mutex);
        const auto process = state->process_contexts.find(mem);
        if (process != state->process_contexts.end())
            package_context = process->second[context_id];
    }
    if (!package_context) {
        LOG_ERROR("{}: no package-decrypt context initialized for slot {} (identifier={})",
            export_name, context_id, log_hex(copied_options.identifier));
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }

    const uint64_t block_offset = static_cast<uint64_t>(copied_options.offset) >> 4;
    std::vector<uint8_t> chunk(std::min<size_t>(size, NPDRM_PACKAGE_DECRYPT_CHUNK_SIZE));
    uint32_t processed = 0;
    while (processed < size) {
        const uint32_t chunk_size = static_cast<uint32_t>(std::min<size_t>(chunk.size(), size - processed));
        const Address chunk_address = buffer.address() + processed;
        if (!read_guest_memory(*mem, chunk_address, chunk.data(), chunk_size)) {
            LOG_ERROR("{}: cannot read package-decrypt buffer at {} (size={})",
                export_name, log_hex(chunk_address), log_hex(chunk_size));
            return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
        }
        if (!decrypt_pkg_data(package_context->crypto, block_offset + processed / 16,
                std::span<uint8_t>(chunk.data(), chunk_size))) {
            LOG_ERROR("{}: package-data decryption failed (context={}, offset={}, size={})",
                export_name, context_id, log_hex(block_offset + processed / 16), log_hex(chunk_size));
            return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
        }
        if (!write_guest_memory(*mem, chunk_address, chunk.data(), chunk_size)) {
            LOG_ERROR("{}: cannot write decrypted package data at {} (size={})",
                export_name, log_hex(chunk_address), log_hex(chunk_size));
            return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
        }
        processed += chunk_size;
    }

    return 0;
}

EXPORT(int, _sceNpDrmPackageInstallFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmPackageInstallStarted) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmPackageTransform, Ptr<const uint8_t> buffer, uint32_t size,
    Ptr<NpDrmPackageHashTransformContext> context, uint32_t flags) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu) {
        LOG_ERROR("{}: no CPU state for thread {}", export_name, thread_id);
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }
    const int32_t result = transform_package_hash(caller->cpu->mem, buffer, size, context, flags);
    if (result < 0)
        LOG_ERROR("{}: hash transform failed (buffer={}, size={}, context={}, flags={}, result={})",
            export_name, log_hex(buffer.address()), log_hex(size), log_hex(context.address()),
            log_hex(flags), log_hex(result));
    return result;
}

EXPORT(int, _sceNpDrmPackageUninstallFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmPackageUninstallStarted) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmSaveDataFormatFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmSaveDataFormatStarted) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmSaveDataInstallFinished) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmSaveDataInstallStarted) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpDrmPackageInstallOngoing) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpDrmPackageIsGameExist) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpDrmPackageUninstallOngoing) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpDrmSaveDataFormatOngoing) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpDrmSaveDataInstallOngoing) {
    return UNIMPLEMENTED();
}
