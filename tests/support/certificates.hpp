#pragma once

#include <filesystem>
#include <memory>
#include <string>

struct evp_pkey_st;
struct x509_st;

namespace tcli::test {

struct CertificateFiles {
    std::filesystem::path chain;
    std::filesystem::path key;
};

struct CertificateOptions {
    std::string names = "DNS:server.test"; // subjectAltName, as openssl.cnf spells it.
    long starts_in = -3600;                // Seconds from now.
    long ends_in = 3600;
    std::string usage = "serverAuth";
    bool rsa = false;
};

// A throwaway certificate authority, generated at run time. Its files go into directory.
class Authority {
public:
    explicit Authority(std::filesystem::path directory);

    // The certificate to trust, in PEM.
    [[nodiscard]] const std::filesystem::path& file() const { return file_; }

    [[nodiscard]] CertificateFiles issue(const CertificateOptions& options = {}) const;
    // Signed by its own key instead of by this authority.
    [[nodiscard]] CertificateFiles self_signed(const CertificateOptions& options = {}) const;

private:
    std::filesystem::path directory_;
    std::filesystem::path file_;
    std::shared_ptr<evp_pkey_st> key_;
    std::shared_ptr<x509_st> certificate_;
};

} // namespace tcli::test
