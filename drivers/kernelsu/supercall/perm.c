#include <linux/types.h>

#include "avc.h"
#include "objsec.h"
#include "supercall/internal.h"
#include "manager/manager_identity.h"
#include "policy/allowlist.h"

#include "compat/kernel_compat.h"

bool only_manager(void)
{
    return is_manager();
}

bool only_root(void)
{
    return ksu_get_uid_t(current_uid()) == 0;
}

bool ksu_require_load_policy_perm(void)
{
    struct av_decision avd;
    u32 sid;
    int rc;

    if (!only_root())
        return false;

    sid = current_sid();
    rc = avc_has_perm_noaudit(&selinux_state, sid, SECINITSID_SECURITY,
                              SECCLASS_SECURITY, SECURITY__LOAD_POLICY,
                              AVC_STRICT, &avd);
    avc_audit(&selinux_state, sid, SECINITSID_SECURITY, SECCLASS_SECURITY,
              SECURITY__LOAD_POLICY, &avd, rc, NULL, 0);
    return rc == 0;
}

bool manager_or_root(void)
{
    return ksu_get_uid_t(current_uid()) == 0 || is_manager();
}

bool always_allow(void)
{
    return true;
}

bool allowed_for_su(void)
{
    bool is_allowed = is_manager() || ksu_is_allow_uid_for_current(ksu_get_uid_t(current_uid()));

    return is_allowed;
}
