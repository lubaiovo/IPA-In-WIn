#pragma once
#include "cf_plist.h"
#include "code_signature.h"

namespace ipa {
bool install_entitlements(const VerifiedCode&, CfValue&);
}
