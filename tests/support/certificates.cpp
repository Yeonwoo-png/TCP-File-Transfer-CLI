#include "certificates.hpp"

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace tcli::test {
namespace {

using Key = std::shared_ptr<EVP_PKEY>;
using Certificate = std::shared_ptr<X509>;

void require(bool succeeded) {
    if (!succeeded) {
        throw std::runtime_error("test certificate failed");
    }
}

Key make_key(bool rsa) {
    Key key(rsa ? EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", std::size_t{2048})
                : EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"),
            EVP_PKEY_free);
    require(key != nullptr);
    return key;
}

void extend(X509* certificate, X509* issuer, int nid, const std::string& value) {
    X509V3_CTX context;
    X509V3_set_ctx(&context, issuer, certificate, nullptr, nullptr, 0);
    const std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
        X509V3_EXT_nconf_nid(nullptr, &context, nid, value.c_str()), X509_EXTENSION_free);
    require(extension && X509_add_ext(certificate, extension.get(), -1) == 1);
}

// A null issuer means self-signed.
Certificate make_certificate(const std::string& name, EVP_PKEY* key, X509* issuer,
                             EVP_PKEY* issuer_key, const CertificateOptions* leaf) {
    Certificate certificate(X509_new(), X509_free);
    require(certificate != nullptr);
    auto* cert = certificate.get();
    std::int64_t serial = 0;
    require(RAND_bytes(reinterpret_cast<unsigned char*>(&serial), 7) == 1);
    const std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subject(X509_NAME_new(),
                                                                       X509_NAME_free);
    require(subject &&
            X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_UTF8,
                                       reinterpret_cast<const unsigned char*>(name.c_str()), -1,
                                       -1, 0) == 1);
    require(X509_set_version(cert, X509_VERSION_3) == 1 &&
            ASN1_INTEGER_set_int64(X509_get_serialNumber(cert), serial) == 1 &&
            X509_set_subject_name(cert, subject.get()) == 1 &&
            X509_set_issuer_name(cert, issuer ? X509_get_subject_name(issuer) : subject.get()) == 1 &&
            X509_gmtime_adj(X509_getm_notBefore(cert), leaf ? leaf->starts_in : -3600) &&
            X509_gmtime_adj(X509_getm_notAfter(cert), leaf ? leaf->ends_in : 3600) &&
            X509_set_pubkey(cert, key) == 1);
    auto* parent = issuer ? issuer : cert;
    extend(cert, parent, NID_subject_key_identifier, "hash");
    if (leaf) {
        extend(cert, parent, NID_basic_constraints, "critical,CA:FALSE");
        extend(cert, parent, NID_ext_key_usage, leaf->usage);
        extend(cert, parent, NID_subject_alt_name, leaf->names);
    } else {
        extend(cert, parent, NID_basic_constraints, "critical,CA:TRUE");
        extend(cert, parent, NID_key_usage, "critical,keyCertSign,cRLSign");
    }
    require(X509_sign(cert, issuer_key, EVP_sha256()) > 0);
    return certificate;
}

struct Close {
    void operator()(std::FILE* file) const { (void)std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, Close>;

File create(const std::filesystem::path& path) {
    File file(std::fopen(path.c_str(), "wbx"));
    require(file != nullptr);
    return file;
}

std::string unique_name() {
    static int count = 0;
    return "certificate-" + std::to_string(++count);
}

CertificateFiles save(const std::filesystem::path& directory, X509* certificate, EVP_PKEY* key) {
    const auto name = unique_name();
    CertificateFiles files{directory / (name + ".pem"), directory / (name + ".key")};
    require(PEM_write_X509(create(files.chain).get(), certificate) == 1);
    require(PEM_write_PrivateKey(create(files.key).get(), key, nullptr, nullptr, 0, nullptr,
                                 nullptr) == 1);
    return files;
}

} // namespace

Authority::Authority(std::filesystem::path directory)
    : directory_(std::move(directory)), key_(make_key(false)),
      certificate_(make_certificate("Synthetic " + unique_name(), key_.get(), nullptr, key_.get(),
                                    nullptr)) {
    file_ = save(directory_, certificate_.get(), key_.get()).chain;
}

CertificateFiles Authority::issue(const CertificateOptions& options) const {
    const auto key = make_key(options.rsa);
    const auto certificate =
        make_certificate("leaf", key.get(), certificate_.get(), key_.get(), &options);
    return save(directory_, certificate.get(), key.get());
}

CertificateFiles Authority::self_signed(const CertificateOptions& options) const {
    const auto key = make_key(options.rsa);
    const auto certificate = make_certificate("leaf", key.get(), nullptr, key.get(), &options);
    return save(directory_, certificate.get(), key.get());
}

} // namespace tcli::test
