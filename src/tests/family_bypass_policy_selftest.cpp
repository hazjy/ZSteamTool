// Offline check for the pure decision rules used by Hooks_FamilyBypass.
// Build target: family_policy_selftest (EXCLUDE_FROM_ALL); it does not touch Steam.
#include "Hook/Hooks_FamilyBypass.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace Hooks_FamilyBypass;

    AppOwnership own{};
    assert(!OwnershipQualifies(own));

    own.bFamilyShared = true;
    own.ExistInPackageNums = 1;
    assert(OwnershipQualifies(own));

    own.bLicenseExpired = true;
    assert(!OwnershipQualifies(own));
    own.bLicenseExpired = false;
    own.ExistInPackageNums = 0;
    assert(!OwnershipQualifies(own));

    AppOwnership borrowed{};
    borrowed.bBorrowed = true;
    borrowed.ExistInPackageNums = 2;
    assert(OwnershipQualifies(borrowed));

    // owner_id rewrite: only enabled + tracked + present + non-zero/non-1.
    assert(ShouldRewriteOwner(true, true, true, 12345));
    assert(!ShouldRewriteOwner(false, true, true, 12345));
    assert(!ShouldRewriteOwner(true, false, true, 12345));
    assert(!ShouldRewriteOwner(true, true, false, 12345));
    assert(!ShouldRewriteOwner(true, true, true, 0));
    assert(!ShouldRewriteOwner(true, true, true, 1));

    std::puts("family_policy_selftest: PASS");
    return 0;
}
