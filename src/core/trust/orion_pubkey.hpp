#pragma once

namespace OrionTrust
{
// ECDSA P-256 release verification key. The matching private key lives only in
// the ORION_SIGNING_KEY Actions secret of the repository that builds the release; rotating the key requires shipping
// a new module build with this header updated.
inline constexpr const char* PublicKeyPem = "-----BEGIN PUBLIC KEY-----\n"
                                            "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEhQ81UPIrnXUuWHHEBL4q/EgvkGBU\n"
                                            "m8OORlXg44oPQZw1hwnfJ6O2DfZfaUgbi/hFB6k8gPrPWdzAq2U9zQxGrg==\n"
                                            "-----END PUBLIC KEY-----\n";
} // namespace OrionTrust
