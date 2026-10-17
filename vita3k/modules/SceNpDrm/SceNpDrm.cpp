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

#include <io/io.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <module/module.h>

#include <mem/functions.h>
#include <packages/license.h>
#include <regmgr/functions.h>
#include <util/bytes.h>

#include "SceNpDrm.h"

#include <fmt/format.h>
#include <spdlog/fmt/bin_to_hex.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/params.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <string>

struct NpDrmCheckActDataOpt {
    Ptr<SceUInt64> start_time;
    Ptr<SceUInt64> expiration_time;
    SceUInt64 padding;
};

static_assert(sizeof(NpDrmCheckActDataOpt) == 16, "NpDrmCheckActDataOpt size mismatch");

enum SceNpDrmErrorCode : uint32_t {
    SCE_NPDRM_SUCCESS = 0,
    SCE_NPDRM_ERROR_INVALID_ARGUMENT = 0x80870001,
    SCE_NPDRM_ERROR_NOT_DEVELOPMENT_UNIT = 0x80870003,
    SCE_NPDRM_ERROR_INVALID_SIGNATURE = 0x80870004,
    SCE_NPDRM_ERROR_INVALID_FORMAT = 0x80870005,
    SCE_NPDRM_ERROR_NOT_ACTIVATED = 0x80870006,
    SCE_NPDRM_ERROR_ACCOUNT_MISMATCH = 0x80870008,
    SCE_NPDRM_ERROR_OPEN_PSID_MISMATCH = 0x80870009,
    SCE_NPDRM_ERROR_GAMECARD_AUTH_FAILED = 0x8087000A,
    SCE_NPDRM_ERROR_ACTIVATION_TYPE_MISMATCH = 0x80870007,
};

constexpr int32_t npdrm_error_result(SceNpDrmErrorCode error) {
    return static_cast<int32_t>(static_cast<uint32_t>(error));
}

template <size_t N>
constexpr std::array<uint8_t, (N - 1) / 2> decode_hex(const char (&hex)[N]) {
    static_assert((N - 1) % 2 == 0);
    std::array<uint8_t, (N - 1) / 2> bytes{};
    const auto value = [](char digit) constexpr -> uint8_t {
        return digit >= '0' && digit <= '9' ? static_cast<uint8_t>(digit - '0')
            : digit >= 'a' && digit <= 'f'  ? static_cast<uint8_t>(digit - 'a' + 10)
                                            : static_cast<uint8_t>(digit - 'A' + 10);
    };
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<uint8_t>((value(hex[i * 2]) << 4) | value(hex[i * 2 + 1]));
    return bytes;
}

// Vita's NPDRM RSA moduli are stored as little-endian limbs.
constexpr auto NPDRM_RIF_RSA_MODULUS_0 = decode_hex(
    "cb8da066d9d7d6ce4115148d8fb6011808324e16887ef08164ce072283f3e7b4"
    "ff61294bb7b5ee8f5a2f3d494809d4277475084778b380d925da88cf4b83c1ea"
    "0f34600dc087a4529380382bd281b2b1460aab1243f35944c9b1a1d8309e6dd2"
    "746d33c7a7d63db966487cb5524b07230eb9d6df2fcf0ca95d84180d41cb5d59"
    "0cd03a42f090818a21ed8fc4fa282223f243c72da950ab2a4c476a2beda7fba0"
    "caf83d6f426b7e20a6410a4634a5c47959ac3016b8ae252217e6437d80c1090a"
    "9a5f36237f50edf523faedb5516e54c42a610bb170a04ae4acb23dd3a3dbb03c"
    "7a06e0084e2760cd864b022c720f4768c293f098ee54132d1b64fa36a5e3cc9c");
constexpr auto NPDRM_RIF_RSA_MODULUS_1 = decode_hex(
    "077572fa0a5f436331f3ed732cf4d7b31f310de1cc64eff36a05f2c43aee7b1c"
    "0b870862468af63d0cb8619fc70444a619fac8bccf79a8bf36b9ea12295f8a13"
    "99c256ea3f604cff7e21ab33ebd200f850eab611fdf9dacac6761876dab1f817"
    "2740a37438e97386ebfc9c41b0934ff94b9588b21fd3c180b0171b2cecb952e8"
    "d5bd2aa92fa610af6b13f0b7a1593c186d239f7ffc1e361e48f140bfc9b91d5c"
    "51c4b06b9ae0018f1775c644ee3c21707428144c75953851bbe9a3790f735aa4"
    "d0e82ad7dd8b2a3616f2b5eb8948916b635b9a992be465c1d3751b362c6d8cf9"
    "bf625d14a83847907894b6e412102fc3ab41d0642e48c5ad87e45c57ae7c348f");
constexpr auto NPDRM_RIF_RSA_MODULUS_2 = decode_hex(
    "f360a72804320fa93b551cffb41e50262d242c1e84593ccda75946f0c4d752e5"
    "3435e65c89c1b2e60bd4cfbf5ce2a967bfb895432c8549202782db397c0bfeeb"
    "81a775d794e06902a8faa8995e37bb68806475f70da89d5c603cabda6353b68a"
    "566344736145f4b589c69eda0702c5f84c4b813c2e429e8b22e00208329b0366"
    "b30da72d612b213e17e509ec81653e713b6f87ee9cffeab3e0770c8ff01449ba"
    "ed5547f592751ebcf7897fb97a1555c79eb3fc6f751779715cb45fd57e2d5967"
    "a5e38b16d8cd3322d89d1bf7d2531c47ee2b3eb2cdd4e7a2ebcea8e39d6d4069"
    "d7fcb46735edb14a1790fc6fb996346b0776ab83458c8004e2c082b5d4b2e0a6");

constexpr std::array<uint8_t, 20> NPDRM_ECDSA_160_PRIME = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00,
    0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
constexpr std::array<uint8_t, 20> NPDRM_ECDSA_160_A = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00,
    0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfc
};
constexpr std::array<uint8_t, 20> NPDRM_ECDSA_160_B = {
    0xa6, 0x8b, 0xed, 0xc3, 0x34, 0x18, 0x02, 0x9c, 0x1d, 0x3c,
    0xe3, 0x3b, 0x9a, 0x32, 0x1f, 0xcc, 0xbb, 0x9e, 0x0f, 0x0b
};
constexpr std::array<uint8_t, 20> NPDRM_ECDSA_160_ORDER = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff,
    0xb5, 0xae, 0x3c, 0x52, 0x3e, 0x63, 0x94, 0x4f, 0x21, 0x27
};
constexpr std::array<uint8_t, 20> NPDRM_ECDSA_160_BASE_X = {
    0x12, 0x8e, 0xc4, 0x25, 0x64, 0x87, 0xfd, 0x8f, 0xdf, 0x64,
    0xe2, 0x43, 0x7b, 0xc0, 0xa1, 0xf6, 0xd5, 0xaf, 0xde, 0x2c
};
constexpr std::array<uint8_t, 20> NPDRM_ECDSA_160_BASE_Y = {
    0x59, 0x58, 0x55, 0x7e, 0xb1, 0xdb, 0x00, 0x12, 0x60, 0x42,
    0x55, 0x24, 0xdb, 0xc3, 0x79, 0xd5, 0xac, 0x5f, 0x4a, 0xdf
};
constexpr std::array<uint8_t, 20> NPDRM_RIF_ECDSA_PUBLIC_X = {
    0x62, 0x27, 0xb0, 0x0a, 0x02, 0x85, 0x6f, 0xb0, 0x41, 0x08,
    0x87, 0x67, 0x19, 0xe0, 0xa0, 0x18, 0x32, 0x91, 0xee, 0xb9
};
constexpr std::array<uint8_t, 20> NPDRM_RIF_ECDSA_PUBLIC_Y = {
    0x6e, 0x73, 0x6a, 0xbf, 0x81, 0xf7, 0x0e, 0xe9, 0x16, 0x1b,
    0x0d, 0xde, 0xb0, 0x26, 0x76, 0x1a, 0xff, 0x7b, 0xc8, 0x5b
};

std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> make_npdrm_rif_public_key(
    std::span<const uint8_t, 256> modulus_little_endian) {
    using Bn = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
    Bn modulus(BN_lebin2bn(modulus_little_endian.data(), static_cast<int>(modulus_little_endian.size()), nullptr), BN_free);
    Bn exponent(BN_new(), BN_free);
    std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr), EVP_PKEY_CTX_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
    if (!modulus || !exponent || !builder || !context || BN_num_bits(modulus.get()) != 2048
        || !BN_is_odd(modulus.get()) || BN_set_word(exponent.get(), 65537) != 1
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

bool verify_rif_rsa_signature(const SceNpDrmLicense &license, const std::array<uint8_t, 512> &signed_data,
    const std::array<uint8_t, 256> &modulus) {
    std::array<uint8_t, 32> digest{};
    if (!SHA256(signed_data.data(), 256, digest.data()))
        return false;

    auto key = make_npdrm_rif_public_key(modulus);
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        key ? EVP_PKEY_CTX_new(key.get(), nullptr) : nullptr, EVP_PKEY_CTX_free);
    return context
        && EVP_PKEY_verify_init(context.get()) == 1
        && EVP_PKEY_CTX_set_rsa_padding(context.get(), RSA_PKCS1_PADDING) == 1
        && EVP_PKEY_CTX_set_signature_md(context.get(), EVP_sha256()) == 1
        && EVP_PKEY_verify(context.get(), license.rsa_signature, sizeof(license.rsa_signature),
               digest.data(), digest.size())
        == 1;
}

bool verify_rif_ecdsa_signature(const SceNpDrmLicense &license) {
    using Bn = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
    using EcGroup = std::unique_ptr<EC_GROUP, decltype(&EC_GROUP_free)>;
    using EcPoint = std::unique_ptr<EC_POINT, decltype(&EC_POINT_free)>;
    using EcKey = std::unique_ptr<EC_KEY, decltype(&EC_KEY_free)>;
    using EcdsaSignature = std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)>;

    std::array<uint8_t, SHA_DIGEST_LENGTH> digest{};
    if (!SHA1(reinterpret_cast<const uint8_t *>(&license), 112, digest.data()))
        return false;

    BN_CTX *raw_context = BN_CTX_new();
    std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> context(raw_context, BN_CTX_free);
    Bn prime(BN_bin2bn(NPDRM_ECDSA_160_PRIME.data(), NPDRM_ECDSA_160_PRIME.size(), nullptr), BN_free);
    Bn coefficient_a(BN_bin2bn(NPDRM_ECDSA_160_A.data(), NPDRM_ECDSA_160_A.size(), nullptr), BN_free);
    Bn coefficient_b(BN_bin2bn(NPDRM_ECDSA_160_B.data(), NPDRM_ECDSA_160_B.size(), nullptr), BN_free);
    Bn order(BN_bin2bn(NPDRM_ECDSA_160_ORDER.data(), NPDRM_ECDSA_160_ORDER.size(), nullptr), BN_free);
    Bn base_x(BN_bin2bn(NPDRM_ECDSA_160_BASE_X.data(), NPDRM_ECDSA_160_BASE_X.size(), nullptr), BN_free);
    Bn base_y(BN_bin2bn(NPDRM_ECDSA_160_BASE_Y.data(), NPDRM_ECDSA_160_BASE_Y.size(), nullptr), BN_free);
    Bn public_x(BN_bin2bn(NPDRM_RIF_ECDSA_PUBLIC_X.data(), NPDRM_RIF_ECDSA_PUBLIC_X.size(), nullptr), BN_free);
    Bn public_y(BN_bin2bn(NPDRM_RIF_ECDSA_PUBLIC_Y.data(), NPDRM_RIF_ECDSA_PUBLIC_Y.size(), nullptr), BN_free);
    Bn cofactor(BN_new(), BN_free);
    if (!context || !prime || !coefficient_a || !coefficient_b || !order || !base_x || !base_y
        || !public_x || !public_y || !cofactor || BN_one(cofactor.get()) != 1)
        return false;

    EcGroup group(EC_GROUP_new_curve_GFp(prime.get(), coefficient_a.get(), coefficient_b.get(), context.get()), EC_GROUP_free);
    EcPoint generator(group ? EC_POINT_new(group.get()) : nullptr, EC_POINT_free);
    EcPoint public_key(group ? EC_POINT_new(group.get()) : nullptr, EC_POINT_free);
    if (!group || !generator || !public_key
        || EC_POINT_set_affine_coordinates(group.get(), generator.get(), base_x.get(), base_y.get(), context.get()) != 1
        || EC_GROUP_set_generator(group.get(), generator.get(), order.get(), cofactor.get()) != 1
        || EC_POINT_set_affine_coordinates(group.get(), public_key.get(), public_x.get(), public_y.get(), context.get()) != 1
        || EC_POINT_is_on_curve(group.get(), public_key.get(), context.get()) != 1)
        return false;

    EcKey key(EC_KEY_new(), EC_KEY_free);
    EcdsaSignature signature(ECDSA_SIG_new(), ECDSA_SIG_free);
    Bn r(BN_bin2bn(license.ecdsa_signature, 20, nullptr), BN_free);
    Bn s(BN_bin2bn(license.ecdsa_signature + 20, 20, nullptr), BN_free);
    if (!key || !signature || !r || !s || EC_KEY_set_group(key.get(), group.get()) != 1
        || EC_KEY_set_public_key(key.get(), public_key.get()) != 1
        || ECDSA_SIG_set0(signature.get(), r.release(), s.release()) != 1)
        return false;

    return ECDSA_do_verify(digest.data(), static_cast<int>(digest.size()), signature.get(), key.get()) == 1;
}

SceNpDrmErrorCode verify_rif_signature(const SceNpDrmLicense &license, SceUInt32 license_size, bool vita) {
    const auto flags = byte_swap(license.flags);
    if (flags & 0x100)
        vita = true;

    std::array<uint8_t, sizeof(SceNpDrmLicense)> signed_data{};
    std::memcpy(signed_data.data(), &license, std::min<size_t>(license_size, signed_data.size()));

    if ((flags & 0x400) && license.flags) {
        if (license_size < sizeof(SceNpDrmLicense)
            || !verify_rif_rsa_signature(license, signed_data, NPDRM_RIF_RSA_MODULUS_1))
            return byte_swap(license.type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
        return SCE_NPDRM_SUCCESS;
    }

    if (license.flags) {
        if (!vita)
            return verify_rif_ecdsa_signature(license)
                ? SCE_NPDRM_SUCCESS
                : SCE_NPDRM_ERROR_INVALID_SIGNATURE;
        if (license_size < sizeof(SceNpDrmLicense))
            return byte_swap(license.type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
        SceUInt64 flags2{};
        std::memcpy(&flags2, signed_data.data() + offsetof(SceNpDrmLicense, flags2), sizeof(flags2));
        flags2 &= ~0x0100000000000000ULL;
        std::memcpy(signed_data.data() + offsetof(SceNpDrmLicense, flags2), &flags2, sizeof(flags2));
        if (!verify_rif_rsa_signature(license, signed_data, NPDRM_RIF_RSA_MODULUS_0))
            return byte_swap(license.type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
        return SCE_NPDRM_SUCCESS;
    }

    if (license_size < sizeof(SceNpDrmLicense)
        || !verify_rif_rsa_signature(license, signed_data, NPDRM_RIF_RSA_MODULUS_2))
        return byte_swap(license.type) ? SCE_NPDRM_ERROR_INVALID_SIGNATURE : SCE_NPDRM_ERROR_INVALID_FORMAT;
    return SCE_NPDRM_SUCCESS;
}

SceUInt64 rif_time_to_filetime(SceUInt64 raw_time, bool start_time) {
    if (!raw_time)
        return start_time ? 63113871600000000ULL : 0x7FFFFFFFFFFFFFFFULL;

    auto time = byte_swap(raw_time);
    if (time != 0x7FFFFFFFFFFFFFFFULL)
        time = time * 1000 + 62135596800000000ULL;
    return time;
}

EXPORT(int, _sceNpDrmCheckActData, Ptr<SceInt32> act_type, Ptr<SceInt32> version_flag,
    Ptr<SceUInt64> account_id, Ptr<const NpDrmCheckActDataOpt> user_args) {
    LOG_INFO("{}: act_type={} version_flag={} account_id={} options={} thread={}", export_name,
        log_hex(act_type.address()), log_hex(version_flag.address()), log_hex(account_id.address()),
        log_hex(user_args.address()), thread_id);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!user_args || !is_valid_addr_len(mem, user_args.address(), sizeof(NpDrmCheckActDataOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    NpDrmCheckActDataOpt options{};
    if (!read_guest_memory(mem, user_args.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    constexpr SceInt32 vita_activation_type = 4;
    constexpr SceInt32 activation_version_flag = 0;
    SceUInt64 emulated_account_id = 0;
    const auto account_id_info = regmgr::get_value_info(emuenv.regmgr, "/CONFIG/NP/", "account_id");
    if (!account_id_info) {
        LOG_WARN("{}: RegMgr /CONFIG/NP/account_id is unavailable; local activation will use account ID 0", export_name);
    } else if (account_id_info->type != REG_TYPE_BIN || account_id_info->size != sizeof(emulated_account_id)) {
        LOG_ERROR("{}: RegMgr /CONFIG/NP/account_id has unexpected type or size ({}, {}); local activation will use account ID 0",
            export_name, static_cast<int>(account_id_info->type), account_id_info->size);
    } else {
        std::array<uint8_t, sizeof(emulated_account_id)> account_id_bytes{};
        if (!regmgr::get_bin_value(emuenv.regmgr, "/CONFIG/NP/", "account_id",
                account_id_bytes.data(), static_cast<uint32_t>(account_id_bytes.size()))) {
            LOG_ERROR("{}: failed to read RegMgr /CONFIG/NP/account_id; local activation will use account ID 0", export_name);
        } else {
            for (size_t i = 0; i < account_id_bytes.size(); ++i)
                emulated_account_id |= static_cast<SceUInt64>(account_id_bytes[i]) << (i * 8);
        }
    }
    constexpr SceUInt64 activation_start_time = 0;
    constexpr SceUInt64 activation_expiration_time = 0x7FFFFFFFFFFFFFFFULL;
    const auto write_output = [&mem](auto destination, const auto &value) {
        if (!destination)
            return true;
        return is_valid_addr_len(mem, destination.address(), sizeof(value))
            && write_guest_memory(mem, destination.address(), &value, sizeof(value));
    };

    if (!write_output(act_type, vita_activation_type)
        || !write_output(version_flag, activation_version_flag)
        || !write_output(account_id, emulated_account_id)
        || !write_output(options.start_time, activation_start_time)
        || !write_output(options.expiration_time, activation_expiration_time))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    LOG_INFO("{}: reporting local Vita activation (type 4, account ID {})", export_name,
        emulated_account_id ? "configured" : "unset");
    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmCheckDrmReset) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmGetFixedRifName, Ptr<char> rif_name, uint64_t account_id) {
    LOG_INFO_SYNC("_sceNpDrmGetFixedRifName: rif_name={}, account_id={}", log_hex(rif_name.address()), log_hex(account_id));
    if (!rif_name)
        return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_ARGUMENT));
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;

    const auto fixed_rif_name = format_rif_file_name(account_id, 1);
    if (!fixed_rif_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    for (size_t i = 0; i <= fixed_rif_name->size(); ++i) {
        if (!Ptr<char>(rif_name.address() + i).valid(mem))
            return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_ARGUMENT));
    }
    std::memcpy(rif_name.get(mem), fixed_rif_name->c_str(), fixed_rif_name->size() + 1);
    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmGetRifInfo, Ptr<const void> license_address, SceUInt32 license_size,
    SceInt32 check_sign, Ptr<const NpDrmGetRifInfoOpt> user_args) {
    if (!license_address || !user_args)
        return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_ARGUMENT));

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (!is_valid_addr_len(mem, user_args.address(), sizeof(NpDrmGetRifInfoOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    NpDrmGetRifInfoOpt options{};
    if (!read_guest_memory(mem, user_args.address(), &options, sizeof(options)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const auto valid_output = [&mem](const auto destination, size_t size) {
        return !destination || is_valid_addr_len(mem, destination.address(), size);
    };
    if (!valid_output(options.content_id, sizeof(SceNpDrmLicense::content_id))
        || !valid_output(options.account_id, sizeof(SceUInt64))
        || !valid_output(options.license_version, sizeof(SceInt32))
        || !valid_output(options.drm_type, sizeof(SceInt32))
        || !valid_output(options.flags, sizeof(SceInt32))
        || !valid_output(options.sku_flags, sizeof(SceUInt32))
        || !valid_output(options.start_time, sizeof(SceUInt64))
        || !valid_output(options.expiration_time, sizeof(SceUInt64))
        || !valid_output(options.extended_flags, sizeof(SceUInt64)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    if (license_size <= 151 || license_size < offsetof(SceNpDrmLicense, flags2) + sizeof(SceUInt64)) {
        const SceInt32 drm_type = 0;
        if (options.drm_type && !write_guest_memory(mem, options.drm_type.address(), &drm_type, sizeof(drm_type)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_SIGNATURE));
    }

    SceNpDrmLicense license{};
    const auto bytes_to_read = std::min<size_t>(license_size, sizeof(license));
    if (!is_valid_addr_len(mem, license_address.address(), bytes_to_read))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!read_guest_memory(mem, license_address.address(), &license, bytes_to_read))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const bool fake_aid = is_no_npdrm_fake_aid(license.aid);
    LOG_INFO("{}: RIF AID raw={}, byte_swapped={}, fake={}", export_name,
        log_hex(license.aid), log_hex(byte_swap(license.aid)), fake_aid);
    LOG_DEBUG("{}: received RIF buffer size={} data={}", export_name, bytes_to_read,
        spdlog::to_hex(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&license), bytes_to_read)));

    const auto signature_result = check_sign
        ? verify_rif_signature(license, license_size,
              license_size >= sizeof(license) && byte_swap(license.type) != 0)
        : SCE_NPDRM_SUCCESS;
    if (signature_result != SCE_NPDRM_SUCCESS && !fake_aid) {
        const SceInt32 drm_type = 0;
        if (options.drm_type && !write_guest_memory(mem, options.drm_type.address(), &drm_type, sizeof(drm_type)))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        LOG_DEBUG("{}: RIF signature validation failed for content_id={}", export_name, license.content_id);
        return RET_ERROR(npdrm_error_result(signature_result));
    }

    const auto license_flags = byte_swap(license.flags);
    const auto drm_type = static_cast<SceInt32>(license_flags & 0xFF);
    const bool short_license = !byte_swap(license.type) || license_size < sizeof(license);
    const auto sku_flags = short_license ? 0u : byte_swap(static_cast<SceUInt32>(license.sku_flag));
    SceInt32 result_flags = ((license_flags & 0x2000) || sku_flags == 1) ? 1 : 0;
    if (byte_swap(license.flags2) & 1)
        result_flags |= 2;
    if (license_flags & 0x100)
        result_flags |= 0x10000;
    if (license_flags & 0x400)
        result_flags |= 0x20000;

    const SceInt32 license_version = byte_swap(license.version);
    const SceUInt64 account_id = license.aid;
    const SceUInt64 start_time = rif_time_to_filetime(license.start_time, true);
    const SceUInt64 expiration_time = rif_time_to_filetime(license.expiration_time, false);
    const SceUInt64 extended_flags = (!short_license || ((license_flags & 0x1000) && license.expiration_time && license_size > 159))
        ? byte_swap(license.flags2) & ~1ULL
        : 0;

    SceNpDrmErrorCode validation_result = signature_result;
    if (validation_result == SCE_NPDRM_SUCCESS) {
        if ((license_flags & 0xFD) && drm_type != 13)
            validation_result = SCE_NPDRM_ERROR_INVALID_FORMAT;
        else if (license_flags & 0x100)
            validation_result = short_license ? SCE_NPDRM_ERROR_INVALID_FORMAT : SCE_NPDRM_ERROR_OPEN_PSID_MISMATCH;
        else if (license_flags & 0x400)
            validation_result = SCE_NPDRM_ERROR_GAMECARD_AUTH_FAILED;
        else if (!drm_type)
            validation_result = SCE_NPDRM_ERROR_NOT_DEVELOPMENT_UNIT;
        else if (drm_type != 13)
            validation_result = SCE_NPDRM_ERROR_NOT_ACTIVATED;
    }

    const auto write_output = [&mem](const auto destination, const auto &value) {
        return !destination || write_guest_memory(mem, destination.address(), &value, sizeof(value));
    };
    const auto write_rif_info = [&](SceUInt64 output_account_id, SceInt32 output_flags,
                                    SceUInt32 output_sku_flags, SceUInt64 output_start_time,
                                    SceUInt64 output_expiration_time, SceUInt64 output_extended_flags) {
        return (!options.content_id || write_guest_memory(mem, options.content_id.address(), license.content_id, sizeof(license.content_id)))
            && write_output(options.account_id, output_account_id)
            && write_output(options.license_version, license_version)
            && write_output(options.drm_type, drm_type)
            && write_output(options.flags, output_flags)
            && write_output(options.sku_flags, output_sku_flags)
            && write_output(options.start_time, output_start_time)
            && write_output(options.expiration_time, output_expiration_time)
            && write_output(options.extended_flags, output_extended_flags);
    };

    if (validation_result != SCE_NPDRM_SUCCESS && fake_aid) {
        const auto fake_sku_flags = byte_swap(static_cast<SceUInt32>(license.sku_flag));
        const SceUInt32 reported_sku_flags = fake_sku_flags == 1 || fake_sku_flags == 3 ? 3 : 0;
        SceInt32 reported_flags = 0;
        if (license_flags & 0x200)
            reported_flags |= 1;
        if (license_flags & 0x100)
            reported_flags |= 0x10000;
        if (byte_swap(license.flags2) & 1)
            reported_flags |= 2;

        if (!write_rif_info(0, reported_flags, reported_sku_flags, 0,
                0x7FFFFFFFFFFFFFFFULL, byte_swap(license.flags2) & ~1ULL))
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        LOG_INFO("{}: accepted NoNpDrm fake RIF for content_id={}", export_name, license.content_id);
        return SCE_NPDRM_SUCCESS;
    }

    if (!write_rif_info(account_id, result_flags, sku_flags, start_time, expiration_time, extended_flags))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    return validation_result == SCE_NPDRM_SUCCESS
        ? SCE_NPDRM_SUCCESS
        : RET_ERROR(npdrm_error_result(validation_result));
}

EXPORT(int, _sceNpDrmGetRifName, Ptr<char> rif_name, uint64_t account_id) {
    LOG_INFO_SYNC("_sceNpDrmGetRifName: rif_name={}, account_id={}", log_hex(rif_name.address()), log_hex(account_id));
    if (!rif_name)
        return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_ARGUMENT));
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;

    const auto account_rif_name = format_rif_file_name(account_id, 0);
    if (!account_rif_name)
        return RET_ERROR(SCE_ERROR_ERRNO_EIO);
    for (size_t i = 0; i <= account_rif_name->size(); ++i) {
        if (!Ptr<char>(rif_name.address() + i).valid(mem))
            return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_ARGUMENT));
    }
    std::memcpy(rif_name.get(mem), account_rif_name->c_str(), account_rif_name->size() + 1);
    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmGetRifNameForInstall, Ptr<char> rif_name, Ptr<const SceNpDrmLicense> license_address, SceUInt32 is_fixed) {
    LOG_INFO_SYNC("_sceNpDrmGetRifNameForInstall: rif_name={}, license={}, is_fixed={}",
        log_hex(rif_name.address()), log_hex(license_address.address()), is_fixed);
    if (!rif_name || !license_address || is_fixed > 1)
        return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_ARGUMENT));

    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    constexpr auto license_header_size = offsetof(SceNpDrmLicense, key_table);
    if (!is_valid_addr_len(mem, license_address.address(), license_header_size))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    SceNpDrmLicense license{};
    if (!read_guest_memory(mem, license_address.address(), &license, license_header_size))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    const bool no_npdrm_fake_aid = is_no_npdrm_fake_aid(license.aid);
    std::string rif_name_value;
    uint64_t format_account_id = 0;
    uint64_t format_kind = 0;
    if (no_npdrm_fake_aid || is_fixed) {
        if (is_fixed && !no_npdrm_fake_aid && !byte_swap(license.type))
            return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_FORMAT));
        const auto parameters = get_rif_file_name_parameters(license);
        format_account_id = parameters.account_id;
        format_kind = parameters.kind;
        const auto formatted_name = format_rif_file_name(format_account_id, format_kind);
        if (!formatted_name)
            return RET_ERROR(SCE_ERROR_ERRNO_EIO);
        rif_name_value = *formatted_name;
    } else {
        const auto content_id_end = std::find(std::begin(license.content_id), std::end(license.content_id), '\0');
        const auto content_id_size = static_cast<size_t>(content_id_end - std::begin(license.content_id));
        if (content_id_size != 36 || license.content_id[6] != '-' || license.content_id[16] != '_'
            || license.content_id[19] != '-'
            || !std::all_of(std::begin(license.content_id), content_id_end, [](unsigned char c) {
                   return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
               }))
            return RET_ERROR(npdrm_error_result(SCE_NPDRM_ERROR_INVALID_FORMAT));
        rif_name_value = fmt::format("{}.rif", std::string(license.content_id, content_id_end));
    }

    if (!is_valid_addr_len(mem, rif_name.address(), rif_name_value.size() + 1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (!write_guest_memory(mem, rif_name.address(), rif_name_value.c_str(), rif_name_value.size() + 1))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);

    if (no_npdrm_fake_aid) {
        LOG_INFO("_sceNpDrmGetRifNameForInstall: mode=NoNpDrm fake AID is_fixed={} format_account_id={} kind={} name={}",
            is_fixed, log_hex(format_account_id), format_kind, rif_name_value);
    } else if (is_fixed) {
        LOG_INFO("_sceNpDrmGetRifNameForInstall: mode=fixed is_fixed={} aid_raw={} aid_byte_swapped={} format_account_id={} kind={} name={}",
            is_fixed, log_hex(license.aid), log_hex(byte_swap(license.aid)), log_hex(format_account_id), format_kind, rif_name_value);
    } else {
        LOG_INFO("_sceNpDrmGetRifNameForInstall: mode=content_id is_fixed={} name={}", is_fixed, rif_name_value);
    }
    return SCE_NPDRM_SUCCESS;
}

EXPORT(int, _sceNpDrmPresetRifProvisionalFlag) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceNpDrmRemoveActData) {
    return UNIMPLEMENTED();
}
