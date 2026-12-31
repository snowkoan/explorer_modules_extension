#include "EnumIDList.h"

#include <algorithm>

EnumIDList::EnumIDList(std::shared_ptr<const Items> items, ULONG index)
    : items_(std::move(items)), index_(index) {
}

IFACEMETHODIMP EnumIDList::Next(ULONG celt, PITEMID_CHILD* rgelt, ULONG* fetched) {
    if (!rgelt || (celt > 1 && !fetched)) {
        return E_POINTER;
    }
    ULONG copied = 0;
    for (; copied < celt && index_ < items_->size(); ++copied, ++index_) {
        // The caller owns what it gets.
        rgelt[copied] = ILCloneChild((*items_)[index_].get());
        if (!rgelt[copied]) {
            break;
        }
    }
    if (fetched) {
        *fetched = copied;
    }
    if (copied == 0 && celt > 0 && index_ < items_->size()) {
        return E_OUTOFMEMORY;
    }
    return copied == celt ? S_OK : S_FALSE;
}

IFACEMETHODIMP EnumIDList::Skip(ULONG celt) {
    const ULONG skipped = std::min(celt, static_cast<ULONG>(items_->size()) - index_);
    index_ += skipped;
    return skipped == celt ? S_OK : S_FALSE;
}

IFACEMETHODIMP EnumIDList::Reset() {
    index_ = 0;
    return S_OK;
}

IFACEMETHODIMP EnumIDList::Clone(IEnumIDList** ppenum) {
    if (!ppenum) {
        return E_POINTER;
    }
    *ppenum = nullptr;
    auto clone = Microsoft::WRL::Make<EnumIDList>(items_, index_);
    if (!clone) {
        return E_OUTOFMEMORY;
    }
    return clone.CopyTo(ppenum);
}
