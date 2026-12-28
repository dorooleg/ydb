#include "data_center_states.h"

#include <util/string/builder.h>

namespace NKikimr {
namespace {

using TDataCenter = NKikimrBlobStorage::TDataCenterState;

} // namespace

std::expected<TDataCenterStates, TString> ParseDataCenterStates(
        const google::protobuf::RepeatedPtrField<NKikimrBlobStorage::TDataCenterStates::TDataCenter>& dataCenters) {
    TDataCenterStates result;
    for (const auto& dataCenter : dataCenters) {
        if (!dataCenter.HasName() || dataCenter.GetName().empty() || result.contains(dataCenter.GetName())) {
            return std::unexpected<TString>(TStringBuilder() << "empty or duplicate DataCenter# " << dataCenter.GetName());
        }
        if (!dataCenter.HasState()) {
            return std::unexpected<TString>(TStringBuilder() << "missing state for DataCenter# " << dataCenter.GetName());
        }
        switch (dataCenter.GetState()) {
            case TDataCenter::INCLUDED:
            case TDataCenter::EXCLUDED:
            case TDataCenter::RECOVERING:
                result.emplace(dataCenter.GetName(), dataCenter.GetState());
                break;
            default:
                return std::unexpected<TString>(TStringBuilder() << "unknown state for DataCenter# " << dataCenter.GetName());
        }
    }
    return result;
}

NKikimrBlobStorage::TDataCenterStates SerializeDataCenterStates(const TDataCenterStates& states) {
    NKikimrBlobStorage::TDataCenterStates result;
    for (const auto& [name, state] : states) {
        auto* dataCenter = result.AddDataCenter();
        dataCenter->SetName(name);
        dataCenter->SetState(state);
    }
    return result;
}

bool ClearDefaultGroupStateFields(NKikimrBlobStorage::TGroupInfo& group) {
    bool changed = false;
    if (group.HasMirror3dcState() && group.GetMirror3dcState() == NKikimrBlobStorage::TGroupState::NORMAL) {
        group.ClearMirror3dcState();
        changed = true;
    }
    for (auto& realm : *group.MutableRings()) {
        if (realm.HasState() && realm.GetState() == TDataCenter::INCLUDED) {
            realm.ClearState();
            changed = true;
        }
    }
    return changed;
}

} // namespace NKikimr
