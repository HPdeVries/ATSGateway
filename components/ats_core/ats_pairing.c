#include "ats_pairing.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_err.h"
#include "esp_random.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"
#endif

#define PEER_MAGIC UINT32_C(0x41545052)
#define PEER_FORMAT_VERSION 1U
#define PEER_FIXED_SIZE 62U
#define PEER_FLAG_ENABLED 0x01U
#define PEER_FLAG_REVOKED 0x02U

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t position;
} pairing_writer_t;

static bool write_bytes(pairing_writer_t *writer, const void *value,
                        size_t length)
{
    if (writer == NULL || writer->data == NULL || value == NULL
            || writer->position > writer->capacity
            || length > writer->capacity - writer->position) {
        return false;
    }
    memcpy(writer->data + writer->position, value, length);
    writer->position += length;
    return true;
}

static bool write_u8(pairing_writer_t *writer, uint8_t value)
{
    return write_bytes(writer, &value, sizeof(value));
}

static bool write_u16(pairing_writer_t *writer, uint16_t value)
{
    const uint8_t bytes[2] = {
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return write_bytes(writer, bytes, sizeof(bytes));
}

static bool write_u32(pairing_writer_t *writer, uint32_t value)
{
    const uint8_t bytes[4] = {
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return write_bytes(writer, bytes, sizeof(bytes));
}

static bool write_u64(pairing_writer_t *writer, uint64_t value)
{
    const uint8_t bytes[8] = {
        (uint8_t)(value >> 56), (uint8_t)(value >> 48),
        (uint8_t)(value >> 40), (uint8_t)(value >> 32),
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return write_bytes(writer, bytes, sizeof(bytes));
}

static uint16_t read_u16(const uint8_t *value)
{
    return ((uint16_t)value[0] << 8) | value[1];
}

static uint32_t read_u32(const uint8_t *value)
{
    return ((uint32_t)value[0] << 24) | ((uint32_t)value[1] << 16)
         | ((uint32_t)value[2] << 8) | value[3];
}

static uint64_t read_u64(const uint8_t *value)
{
    return ((uint64_t)value[0] << 56) | ((uint64_t)value[1] << 48)
         | ((uint64_t)value[2] << 40) | ((uint64_t)value[3] << 32)
         | ((uint64_t)value[4] << 24) | ((uint64_t)value[5] << 16)
         | ((uint64_t)value[6] << 8) | value[7];
}

static uint32_t pairing_crc32(const uint8_t *data, size_t length)
{
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8U; ++bit) {
            const uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
            crc = (crc >> 1) ^ (UINT32_C(0xEDB88320) & mask);
        }
    }
    return ~crc;
}

static size_t bounded_string_length(const char *value, size_t capacity,
                                    bool device_id)
{
    if (value == NULL || capacity == 0U) {
        return 0U;
    }
    size_t length = 0;
    while (length < capacity && value[length] != '\0') {
        const unsigned char character = (unsigned char)value[length];
        if (character < 0x20U || character == 0x7FU) {
            return 0U;
        }
        if (device_id && !((character >= 'a' && character <= 'z')
                || (character >= 'A' && character <= 'Z')
                || (character >= '0' && character <= '9')
                || character == '-' || character == '_'
                || character == '.')) {
            return 0U;
        }
        ++length;
    }
    return length < capacity ? length : 0U;
}

static size_t bounded_pem_length(const char *value, size_t capacity)
{
    if (value == NULL || capacity == 0U) {
        return 0U;
    }
    size_t length = 0U;
    while (length < capacity && value[length] != '\0') {
        const unsigned char character = (unsigned char)value[length];
        if ((character < 0x20U && character != '\r' && character != '\n')
                || character == 0x7FU) {
            return 0U;
        }
        ++length;
    }
    return length < capacity ? length : 0U;
}

static bool fingerprint_present(
    const uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    uint8_t combined = 0U;
    for (size_t i = 0; i < ATS_PAIRING_FINGERPRINT_SIZE; ++i) {
        combined |= fingerprint[i];
    }
    return combined != 0U;
}

static bool certificate_looks_like_pem(const char *certificate,
                                       size_t length)
{
    static const char header[] = "-----BEGIN CERTIFICATE-----";
    static const char footer[] = "-----END CERTIFICATE-----";
    return length > sizeof(header) + sizeof(footer)
        && memcmp(certificate, header, sizeof(header) - 1U) == 0
        && strstr(certificate, footer) != NULL;
}

static bool peer_is_valid(const ats_pairing_peer_t *peer,
                          size_t *device_length, size_t *name_length,
                          size_t *certificate_length)
{
    if (peer == NULL || device_length == NULL || name_length == NULL
            || certificate_length == NULL
            || (peer->enabled && peer->revoked)) {
        return false;
    }
    *device_length = bounded_string_length(
        peer->device_id, sizeof(peer->device_id), true);
    *name_length = bounded_string_length(peer->name, sizeof(peer->name), false);
    *certificate_length = bounded_pem_length(
        peer->certificate_pem, sizeof(peer->certificate_pem));
    return *device_length > 0U && *device_length <= UINT8_MAX
        && *name_length > 0U && *name_length <= UINT8_MAX
        && *certificate_length > 0U && *certificate_length <= UINT16_MAX
        && certificate_looks_like_pem(
            peer->certificate_pem, *certificate_length)
        && fingerprint_present(peer->fingerprint);
}

bool ats_pairing_peer_encode(const ats_pairing_peer_t *peer,
                             uint8_t *output, size_t capacity,
                             size_t *output_length)
{
    if (output_length != NULL) {
        *output_length = 0U;
    }
    size_t device_length = 0U;
    size_t name_length = 0U;
    size_t certificate_length = 0U;
    if (output == NULL || output_length == NULL
            || !peer_is_valid(peer, &device_length, &name_length,
                              &certificate_length)) {
        return false;
    }
    const size_t required = PEER_FIXED_SIZE + device_length + name_length
                          + certificate_length;
    if (required > ATS_PAIRING_PEER_RECORD_MAX_ENCODED
            || capacity < required) {
        return false;
    }

    pairing_writer_t writer = {
        .data = output,
        .capacity = capacity,
    };
    const uint8_t flags = (peer->enabled ? PEER_FLAG_ENABLED : 0U)
                        | (peer->revoked ? PEER_FLAG_REVOKED : 0U);
    if (!(write_u32(&writer, PEER_MAGIC)
          && write_u8(&writer, PEER_FORMAT_VERSION)
          && write_u8(&writer, flags)
          && write_u16(&writer, peer->protocol_major)
          && write_u16(&writer, peer->protocol_minor)
          && write_u32(&writer, peer->capabilities)
          && write_u64(&writer, peer->last_seen)
          && write_u8(&writer, (uint8_t)device_length)
          && write_u8(&writer, (uint8_t)name_length)
          && write_u16(&writer, (uint16_t)certificate_length)
          && write_bytes(&writer, peer->fingerprint,
                         sizeof(peer->fingerprint))
          && write_bytes(&writer, peer->device_id, device_length)
          && write_bytes(&writer, peer->name, name_length)
          && write_bytes(&writer, peer->certificate_pem,
                         certificate_length))) {
        return false;
    }
    const uint32_t crc = pairing_crc32(output, writer.position);
    if (!write_u32(&writer, crc) || writer.position != required) {
        return false;
    }
    *output_length = writer.position;
    return true;
}

bool ats_pairing_peer_decode(const uint8_t *data, size_t length,
                             ats_pairing_peer_t *peer)
{
    if (data == NULL || peer == NULL || length < PEER_FIXED_SIZE
            || length > ATS_PAIRING_PEER_RECORD_MAX_ENCODED
            || read_u32(data) != PEER_MAGIC
            || data[4] != PEER_FORMAT_VERSION) {
        return false;
    }
    const uint8_t flags = data[5];
    if ((flags & ~(PEER_FLAG_ENABLED | PEER_FLAG_REVOKED)) != 0U
            || (flags & (PEER_FLAG_ENABLED | PEER_FLAG_REVOKED))
                == (PEER_FLAG_ENABLED | PEER_FLAG_REVOKED)) {
        return false;
    }
    const size_t device_length = data[22];
    const size_t name_length = data[23];
    const size_t certificate_length = read_u16(data + 24U);
    const size_t expected = PEER_FIXED_SIZE + device_length + name_length
                          + certificate_length;
    if (device_length == 0U || device_length >= ATS_PAIRING_DEVICE_ID_CAPACITY
            || name_length == 0U || name_length >= ATS_PAIRING_NAME_CAPACITY
            || certificate_length == 0U
            || certificate_length >= ATS_PAIRING_CERTIFICATE_PEM_CAPACITY
            || expected != length
            || pairing_crc32(data, length - 4U)
                != read_u32(data + length - 4U)) {
        return false;
    }

    ats_pairing_peer_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    candidate.enabled = (flags & PEER_FLAG_ENABLED) != 0U;
    candidate.revoked = (flags & PEER_FLAG_REVOKED) != 0U;
    candidate.protocol_major = read_u16(data + 6U);
    candidate.protocol_minor = read_u16(data + 8U);
    candidate.capabilities = read_u32(data + 10U);
    candidate.last_seen = read_u64(data + 14U);
    memcpy(candidate.fingerprint, data + 26U, sizeof(candidate.fingerprint));
    size_t position = 26U + sizeof(candidate.fingerprint);
    memcpy(candidate.device_id, data + position, device_length);
    position += device_length;
    memcpy(candidate.name, data + position, name_length);
    position += name_length;
    memcpy(candidate.certificate_pem, data + position, certificate_length);

    size_t checked_device_length = 0U;
    size_t checked_name_length = 0U;
    size_t checked_certificate_length = 0U;
    if (!peer_is_valid(&candidate, &checked_device_length,
                       &checked_name_length, &checked_certificate_length)
            || checked_device_length != device_length
            || checked_name_length != name_length
            || checked_certificate_length != certificate_length) {
        return false;
    }
    *peer = candidate;
    return true;
}

#ifdef ESP_PLATFORM

#define PAIRING_NVS_NAMESPACE "ats_pairing"
#define IDENTITY_VERSION 1U

static ats_pairing_status_t initialise_storage(void)
{
    const esp_err_t result = nvs_flash_init();
    return result == ESP_OK ? ATS_PAIRING_OK : ATS_PAIRING_STORAGE_ERROR;
}

static ats_pairing_status_t hash_certificate(const char *certificate_pem,
                                             uint8_t fingerprint[32],
                                             bool require_ca,
                                             mbedtls_x509_crt *parsed_out)
{
    if (certificate_pem == NULL || fingerprint == NULL) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        return ATS_PAIRING_CRYPTO_ERROR;
    }
    mbedtls_x509_crt local;
    mbedtls_x509_crt *certificate = parsed_out != NULL ? parsed_out : &local;
    mbedtls_x509_crt_init(certificate);
    const size_t certificate_length = bounded_pem_length(
        certificate_pem, ATS_PAIRING_CERTIFICATE_PEM_CAPACITY);
    if (certificate_length == 0U
            || !certificate_looks_like_pem(certificate_pem,
                                           certificate_length)) {
        if (parsed_out == NULL) {
            mbedtls_x509_crt_free(certificate);
        }
        return ATS_PAIRING_CORRUPT;
    }

    if (mbedtls_x509_crt_parse(
            certificate, (const unsigned char *)certificate_pem,
            certificate_length + 1U) != 0
            || (require_ca
                && mbedtls_x509_crt_get_ca_istrue(certificate) != 1)) {
        if (parsed_out == NULL) {
            mbedtls_x509_crt_free(certificate);
        }
        return ATS_PAIRING_CORRUPT;
    }
    size_t hash_length = 0U;
    const psa_status_t hash_result = psa_hash_compute(
        PSA_ALG_SHA_256, certificate->raw.p, certificate->raw.len,
        fingerprint, ATS_PAIRING_FINGERPRINT_SIZE, &hash_length);
    if (hash_result != PSA_SUCCESS
            || hash_length != ATS_PAIRING_FINGERPRINT_SIZE) {
        if (parsed_out == NULL) {
            mbedtls_x509_crt_free(certificate);
        }
        return ATS_PAIRING_CRYPTO_ERROR;
    }
    if (parsed_out == NULL) {
        mbedtls_x509_crt_free(certificate);
    }
    return ATS_PAIRING_OK;
}

ats_pairing_status_t ats_pairing_certificate_fingerprint(
    const char *certificate_pem,
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    return hash_certificate(certificate_pem, fingerprint, true, NULL);
}

static ats_pairing_status_t validate_identity(
    const ats_pairing_identity_t *identity, const char *expected_device_id)
{
    if (identity == NULL || expected_device_id == NULL
            || strcmp(identity->device_id, expected_device_id) != 0) {
        return ATS_PAIRING_CORRUPT;
    }
    const size_t key_length = bounded_pem_length(
        identity->private_key_pem, sizeof(identity->private_key_pem));
    if (key_length == 0U) {
        return ATS_PAIRING_CORRUPT;
    }

    mbedtls_pk_context key;
    mbedtls_x509_crt certificate;
    mbedtls_pk_init(&key);
    mbedtls_x509_crt_init(&certificate);
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    ats_pairing_status_t status = hash_certificate(
        identity->certificate_pem, fingerprint, true, &certificate);
    if (status == ATS_PAIRING_OK
            && mbedtls_pk_parse_key(
                &key, (const unsigned char *)identity->private_key_pem,
                key_length + 1U, NULL, 0U) != 0) {
        status = ATS_PAIRING_CORRUPT;
    }
    if (status == ATS_PAIRING_OK
            && (mbedtls_pk_check_pair(&certificate.pk, &key) != 0
                || memcmp(fingerprint, identity->fingerprint,
                          sizeof(fingerprint)) != 0)) {
        status = ATS_PAIRING_CORRUPT;
    }
    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&certificate);
    return status;
}

static ats_pairing_status_t generate_identity(
    const char *device_id, ats_pairing_identity_t *identity)
{
    if (bounded_string_length(device_id, ATS_PAIRING_DEVICE_ID_CAPACITY,
                              true) == 0U
            || identity == NULL) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        return ATS_PAIRING_CRYPTO_ERROR;
    }

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(
        &attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256U);
    psa_set_key_usage_flags(
        &attributes, PSA_KEY_USAGE_EXPORT | PSA_KEY_USAGE_SIGN_HASH
                   | PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(
        &attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));

    mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
    mbedtls_pk_context key;
    mbedtls_x509write_cert certificate;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&certificate);
    ats_pairing_status_t status = ATS_PAIRING_CRYPTO_ERROR;

    if (psa_generate_key(&attributes, &key_id) != PSA_SUCCESS
            || mbedtls_pk_copy_from_psa(key_id, &key) != 0) {
        goto done;
    }

    ats_pairing_identity_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    snprintf(candidate.device_id, sizeof(candidate.device_id), "%s",
             device_id);
    if (mbedtls_pk_write_key_pem(
            &key, (unsigned char *)candidate.private_key_pem,
            sizeof(candidate.private_key_pem)) != 0) {
        goto done;
    }

    char distinguished_name[ATS_PAIRING_DEVICE_ID_CAPACITY + 4U];
    snprintf(distinguished_name, sizeof(distinguished_name), "CN=%s",
             device_id);
    uint8_t serial[16];
    esp_fill_random(serial, sizeof(serial));
    serial[0] &= 0x7FU;
    serial[0] |= 0x01U;

    mbedtls_x509write_crt_set_version(
        &certificate, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&certificate, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&certificate, &key);
    mbedtls_x509write_crt_set_issuer_key(&certificate, &key);
    if (mbedtls_x509write_crt_set_subject_name(
            &certificate, distinguished_name) != 0
            || mbedtls_x509write_crt_set_issuer_name(
                &certificate, distinguished_name) != 0
            || mbedtls_x509write_crt_set_serial_raw(
                &certificate, serial, sizeof(serial)) != 0
            || mbedtls_x509write_crt_set_validity(
                &certificate, "20240101000000", "20491231235959") != 0
            || mbedtls_x509write_crt_set_basic_constraints(
                &certificate, 1, 0) != 0
            || mbedtls_x509write_crt_set_key_usage(
                &certificate, MBEDTLS_X509_KU_DIGITAL_SIGNATURE
                            | MBEDTLS_X509_KU_KEY_CERT_SIGN) != 0
            || mbedtls_x509write_crt_pem(
                &certificate, (unsigned char *)candidate.certificate_pem,
                sizeof(candidate.certificate_pem)) != 0) {
        goto done;
    }

    status = hash_certificate(candidate.certificate_pem,
                              candidate.fingerprint, true, NULL);
    if (status == ATS_PAIRING_OK) {
        *identity = candidate;
    }

done:
    if (!mbedtls_svc_key_id_is_null(key_id)) {
        (void)psa_destroy_key(key_id);
    }
    psa_reset_key_attributes(&attributes);
    mbedtls_x509write_crt_free(&certificate);
    mbedtls_pk_free(&key);
    return status;
}

static ats_pairing_status_t persist_identity(
    const ats_pairing_identity_t *identity)
{
    nvs_handle_t handle;
    if (nvs_open(PAIRING_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    esp_err_t result = nvs_set_str(handle, "id_device", identity->device_id);
    if (result == ESP_OK) {
        result = nvs_set_str(handle, "id_key", identity->private_key_pem);
    }
    if (result == ESP_OK) {
        result = nvs_set_str(handle, "id_cert", identity->certificate_pem);
    }
    if (result == ESP_OK) {
        result = nvs_set_blob(handle, "id_fpr", identity->fingerprint,
                              sizeof(identity->fingerprint));
    }
    if (result == ESP_OK) {
        result = nvs_set_u8(handle, "id_version", IDENTITY_VERSION);
    }
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result == ESP_OK ? ATS_PAIRING_OK : ATS_PAIRING_STORAGE_ERROR;
}

static ats_pairing_status_t load_identity(ats_pairing_identity_t *identity)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(
        PAIRING_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ATS_PAIRING_NOT_FOUND;
    }
    if (result != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }

    uint8_t version = 0U;
    ats_pairing_identity_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    size_t length = sizeof(candidate.device_id);
    result = nvs_get_u8(handle, "id_version", &version);
    if (result == ESP_OK) {
        result = nvs_get_str(handle, "id_device", candidate.device_id,
                             &length);
    }
    length = sizeof(candidate.private_key_pem);
    if (result == ESP_OK) {
        result = nvs_get_str(handle, "id_key", candidate.private_key_pem,
                             &length);
    }
    length = sizeof(candidate.certificate_pem);
    if (result == ESP_OK) {
        result = nvs_get_str(handle, "id_cert", candidate.certificate_pem,
                             &length);
    }
    length = sizeof(candidate.fingerprint);
    if (result == ESP_OK) {
        result = nvs_get_blob(handle, "id_fpr", candidate.fingerprint,
                              &length);
    }
    nvs_close(handle);

    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ATS_PAIRING_NOT_FOUND;
    }
    if (result != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    if (version != IDENTITY_VERSION
            || length != sizeof(candidate.fingerprint)) {
        return ATS_PAIRING_CORRUPT;
    }
    *identity = candidate;
    return ATS_PAIRING_OK;
}

ats_pairing_status_t ats_pairing_identity_load_or_create(
    const char *device_id, ats_pairing_identity_t *identity)
{
    if (bounded_string_length(device_id, ATS_PAIRING_DEVICE_ID_CAPACITY,
                              true) == 0U
            || identity == NULL) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    ats_pairing_status_t status = initialise_storage();
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    status = load_identity(identity);
    if (status == ATS_PAIRING_OK) {
        return validate_identity(identity, device_id);
    }
    if (status != ATS_PAIRING_NOT_FOUND) {
        return status;
    }
    status = generate_identity(device_id, identity);
    return status == ATS_PAIRING_OK ? persist_identity(identity) : status;
}

static void peer_key(size_t slot, char key[8])
{
    snprintf(key, 8U, "peer_%u", (unsigned)slot);
}

static ats_pairing_status_t load_peer_from_handle(
    nvs_handle_t handle, size_t slot, ats_pairing_peer_t *peer)
{
    char key[8];
    peer_key(slot, key);
    size_t length = 0U;
    esp_err_t result = nvs_get_blob(handle, key, NULL, &length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ATS_PAIRING_NOT_FOUND;
    }
    if (result != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    if (length < PEER_FIXED_SIZE
            || length > ATS_PAIRING_PEER_RECORD_MAX_ENCODED) {
        return ATS_PAIRING_CORRUPT;
    }
    uint8_t encoded[ATS_PAIRING_PEER_RECORD_MAX_ENCODED];
    result = nvs_get_blob(handle, key, encoded, &length);
    if (result != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    return ats_pairing_peer_decode(encoded, length, peer)
        ? ATS_PAIRING_OK : ATS_PAIRING_CORRUPT;
}

ats_pairing_status_t ats_pairing_peer_load(size_t slot,
                                           ats_pairing_peer_t *peer)
{
    if (slot >= ATS_PAIRING_MAX_PEERS || peer == NULL) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    ats_pairing_status_t status = initialise_storage();
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    nvs_handle_t handle;
    const esp_err_t result = nvs_open(
        PAIRING_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ATS_PAIRING_NOT_FOUND;
    }
    if (result != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    status = load_peer_from_handle(handle, slot, peer);
    nvs_close(handle);
    return status;
}

ats_pairing_status_t ats_pairing_peer_find(const char *device_id,
                                           ats_pairing_peer_t *peer,
                                           size_t *slot)
{
    if (bounded_string_length(device_id, ATS_PAIRING_DEVICE_ID_CAPACITY,
                              true) == 0U) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    for (size_t index = 0; index < ATS_PAIRING_MAX_PEERS; ++index) {
        ats_pairing_peer_t candidate;
        const ats_pairing_status_t status = ats_pairing_peer_load(
            index, &candidate);
        if (status == ATS_PAIRING_NOT_FOUND) {
            continue;
        }
        if (status != ATS_PAIRING_OK) {
            return status;
        }
        if (strcmp(candidate.device_id, device_id) == 0) {
            if (peer != NULL) {
                *peer = candidate;
            }
            if (slot != NULL) {
                *slot = index;
            }
            return ATS_PAIRING_OK;
        }
    }
    return ATS_PAIRING_NOT_FOUND;
}

static ats_pairing_status_t validate_peer_certificate(
    const ats_pairing_peer_t *peer)
{
    size_t device_length = 0U;
    size_t name_length = 0U;
    size_t certificate_length = 0U;
    if (!peer_is_valid(peer, &device_length, &name_length,
                       &certificate_length)) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    const ats_pairing_status_t status = hash_certificate(
        peer->certificate_pem, fingerprint, true, NULL);
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    return memcmp(fingerprint, peer->fingerprint, sizeof(fingerprint)) == 0
        ? ATS_PAIRING_OK : ATS_PAIRING_CORRUPT;
}

ats_pairing_status_t ats_pairing_peer_save(const ats_pairing_peer_t *peer)
{
    ats_pairing_status_t status = validate_peer_certificate(peer);
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    status = initialise_storage();
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    uint8_t encoded[ATS_PAIRING_PEER_RECORD_MAX_ENCODED];
    size_t encoded_length = 0U;
    if (!ats_pairing_peer_encode(peer, encoded, sizeof(encoded),
                                 &encoded_length)) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }

    nvs_handle_t handle;
    if (nvs_open(PAIRING_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    size_t target = ATS_PAIRING_MAX_PEERS;
    size_t first_empty = ATS_PAIRING_MAX_PEERS;
    for (size_t index = 0; index < ATS_PAIRING_MAX_PEERS; ++index) {
        ats_pairing_peer_t candidate;
        status = load_peer_from_handle(handle, index, &candidate);
        if (status == ATS_PAIRING_NOT_FOUND) {
            if (first_empty == ATS_PAIRING_MAX_PEERS) {
                first_empty = index;
            }
            continue;
        }
        if (status != ATS_PAIRING_OK) {
            nvs_close(handle);
            return status;
        }
        if (strcmp(candidate.device_id, peer->device_id) == 0) {
            target = index;
            break;
        }
    }
    if (target == ATS_PAIRING_MAX_PEERS) {
        target = first_empty;
    }
    if (target == ATS_PAIRING_MAX_PEERS) {
        nvs_close(handle);
        return ATS_PAIRING_FULL;
    }
    char key[8];
    peer_key(target, key);
    esp_err_t result = nvs_set_blob(handle, key, encoded, encoded_length);
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result == ESP_OK ? ATS_PAIRING_OK : ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_clear_all(void)
{
    const ats_pairing_status_t status = initialise_storage();
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    nvs_handle_t handle;
    if (nvs_open(PAIRING_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    for (size_t slot = 0; slot < ATS_PAIRING_MAX_PEERS; ++slot) {
        char key[8];
        peer_key(slot, key);
        const esp_err_t result = nvs_erase_key(handle, key);
        if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
            nvs_close(handle);
            return ATS_PAIRING_STORAGE_ERROR;
        }
    }
    const esp_err_t committed = nvs_commit(handle);
    nvs_close(handle);
    return committed == ESP_OK ? ATS_PAIRING_OK : ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_revoke(const char *device_id)
{
    size_t slot = 0U;
    ats_pairing_status_t status = ats_pairing_peer_find(
        device_id, NULL, &slot);
    if (status != ATS_PAIRING_OK) {
        return status;
    }
    nvs_handle_t handle;
    if (nvs_open(PAIRING_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return ATS_PAIRING_STORAGE_ERROR;
    }
    char key[8];
    peer_key(slot, key);
    esp_err_t result = nvs_erase_key(handle, key);
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result == ESP_OK ? ATS_PAIRING_OK : ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_count(size_t *count)
{
    if (count == NULL) {
        return ATS_PAIRING_INVALID_ARGUMENT;
    }
    *count = 0U;
    for (size_t slot = 0; slot < ATS_PAIRING_MAX_PEERS; ++slot) {
        ats_pairing_peer_t peer;
        const ats_pairing_status_t status = ats_pairing_peer_load(slot, &peer);
        if (status == ATS_PAIRING_NOT_FOUND) {
            continue;
        }
        if (status != ATS_PAIRING_OK) {
            return status;
        }
        ++*count;
    }
    return ATS_PAIRING_OK;
}

#else

ats_pairing_status_t ats_pairing_certificate_fingerprint(
    const char *certificate_pem,
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    (void)certificate_pem;
    (void)fingerprint;
    return ATS_PAIRING_CRYPTO_ERROR;
}

ats_pairing_status_t ats_pairing_identity_load_or_create(
    const char *device_id, ats_pairing_identity_t *identity)
{
    (void)device_id;
    (void)identity;
    return ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_save(const ats_pairing_peer_t *peer)
{
    (void)peer;
    return ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_clear_all(void)
{
    return ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_load(size_t slot,
                                           ats_pairing_peer_t *peer)
{
    (void)slot;
    (void)peer;
    return ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_find(const char *device_id,
                                           ats_pairing_peer_t *peer,
                                           size_t *slot)
{
    (void)device_id;
    (void)peer;
    (void)slot;
    return ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_revoke(const char *device_id)
{
    (void)device_id;
    return ATS_PAIRING_STORAGE_ERROR;
}

ats_pairing_status_t ats_pairing_peer_count(size_t *count)
{
    (void)count;
    return ATS_PAIRING_STORAGE_ERROR;
}

#endif
