#include <hgl/ecs/support/cull/CullDiagnosticIdentityMap.h>

namespace hgl::ecs
{
    uint32_t CullDiagnosticIdentityMap::Register(
        const CullDiagnosticIdentity &identity)
    {
        if (!identity.IsValid())
            return kInvalidIdentityRow;

        uint32_t existing = kInvalidIdentityRow;
        if (Find(identity, existing))
            return existing;

        identities_.Add(identity);
        return static_cast<uint32_t>(identities_.GetCount());
    }

    bool CullDiagnosticIdentityMap::Resolve(
        uint32_t identity_row,
        CullDiagnosticIdentity &out_identity) const
    {
        if (identity_row == kInvalidIdentityRow)
            return false;

        const int index = static_cast<int>(identity_row - 1u);
        if (index < 0 || index >= identities_.GetCount())
            return false;

        out_identity = identities_[index];
        return out_identity.IsValid();
    }

    bool CullDiagnosticIdentityMap::Find(
        const CullDiagnosticIdentity &identity,
        uint32_t &out_identity_row) const
    {
        if (!identity.IsValid())
        {
            out_identity_row = kInvalidIdentityRow;
            return false;
        }

        for (int i = 0; i < identities_.GetCount(); ++i)
        {
            if (identities_[i] == identity)
            {
                out_identity_row = static_cast<uint32_t>(i + 1);
                return true;
            }
        }

        out_identity_row = kInvalidIdentityRow;
        return false;
    }

    uint32_t CullDiagnosticIdentityMap::GetCount() const
    {
        return static_cast<uint32_t>(identities_.GetCount());
    }

    void CullDiagnosticIdentityMap::Clear()
    {
        identities_.Clear();
    }
}
