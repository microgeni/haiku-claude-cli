// app_identity.h — which application this GUI binary is.
//
// A dev build (build/Claude) carries its own signature and name, "Claude
// (dev)", so it can run beside the installed app without sharing an
// identity (docs/DEV_RELOAD_PLAN.md item 10). The signature is therefore
// read from the executable's own app_signature resource rather than
// compiled in: the same object code is linked into both, and install-gui
// and package re-stamp the installed copy as the product.
#ifndef APP_IDENTITY_H
#define APP_IDENTITY_H

#include <string>

namespace identity {

// The product's signature — what Genio and other apps address.
extern const char* const kProductSignature;

// This executable's signature, from its own resources; the product's when
// it cannot be read. Cached after the first call.
const std::string& AppSignature();

// True when this is a build carrying a signature other than the product's.
bool IsDevBuild();

// "Claude", or "Claude (dev)" for a dev build — for titles and About.
std::string AppName();

}  // namespace identity

#endif  // APP_IDENTITY_H
