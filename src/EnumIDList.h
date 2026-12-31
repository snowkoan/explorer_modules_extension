#pragma once

#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <memory>
#include <vector>

// Enumerates a fixed list of items. Clones share the list, which never changes.
class EnumIDList final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IEnumIDList> {
public:
    using Items = std::vector<Pidl::UniqueChild>;

    explicit EnumIDList(std::shared_ptr<const Items> items, ULONG index = 0);

    IFACEMETHODIMP Next(ULONG celt, PITEMID_CHILD* rgelt, ULONG* fetched) override;
    IFACEMETHODIMP Skip(ULONG celt) override;
    IFACEMETHODIMP Reset() override;
    IFACEMETHODIMP Clone(IEnumIDList** ppenum) override;

private:
    std::shared_ptr<const Items> items_;
    ULONG index_;
};
