#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    class CullDiagnosticIdentityMap
    {
    public:
        static constexpr uint32_t kInvalidIdentityRow = 0u;

        uint32_t Register(const CullDiagnosticIdentity &identity);
        bool Resolve(uint32_t identity_row,
                     CullDiagnosticIdentity &out_identity) const;
        bool Find(const CullDiagnosticIdentity &identity,
                  uint32_t &out_identity_row) const;
        uint32_t GetCount() const;
        void Clear();

    private:
        hgl::ValueArray<CullDiagnosticIdentity> identities_;
    };
}
