#include <ydb/core/blobstorage/base/data_center_states.h>
#include <ydb/core/protos/blobstorage.pb.h>
#include <ydb/core/protos/blobstorage_base.pb.h>
#include <ydb/core/protos/blobstorage_config.pb.h>

#include <google/protobuf/text_format.h>

#include <library/cpp/testing/gtest/gtest.h>
#include <util/string/hex.h>

#include <algorithm>

namespace NKikimr {
namespace {

using TDataCenterState = NKikimrBlobStorage::TDataCenterState;

TEST(DataCenterStates, ParseValidateAndRoundTrip) {
    NKikimrBlobStorage::TDefineDataCenterStates command;
    auto* included = command.AddDataCenter();
    included->SetName("included");
    included->SetState(TDataCenterState::INCLUDED);
    auto* excluded = command.AddDataCenter();
    excluded->SetName("excluded");
    excluded->SetState(TDataCenterState::EXCLUDED);
    auto* recovering = command.AddDataCenter();
    recovering->SetName("recovering");
    recovering->SetState(TDataCenterState::RECOVERING);
    const auto states = ParseDataCenterStates(command.GetDataCenter());
    ASSERT_TRUE(states.has_value()) << states.error();
    EXPECT_EQ(states->size(), 3);
    EXPECT_EQ(states->at("included"), TDataCenterState::INCLUDED);
    EXPECT_EQ(states->at("excluded"), TDataCenterState::EXCLUDED);
    EXPECT_EQ(states->at("recovering"), TDataCenterState::RECOVERING);
    const auto serialized = SerializeDataCenterStates(*states);
    EXPECT_EQ(serialized.DataCenterSize(), 3);
    const auto restored = ParseDataCenterStates(serialized);
    ASSERT_TRUE(restored.has_value()) << restored.error();
    EXPECT_EQ(*states, *restored);

    // Duplicate names must be rejected even when their first definition is INCLUDED.
    command.AddDataCenter()->CopyFrom(*included);
    EXPECT_FALSE(ParseDataCenterStates(command.GetDataCenter()).has_value());
    command.MutableDataCenter()->RemoveLast();
    command.MutableDataCenter(0)->ClearState();
    EXPECT_FALSE(ParseDataCenterStates(command.GetDataCenter()).has_value());
    command.MutableDataCenter(0)->SetState(TDataCenterState::INCLUDED);
    command.MutableDataCenter(0)->SetName("");
    EXPECT_FALSE(ParseDataCenterStates(command.GetDataCenter()).has_value());
}

TEST(DataCenterStates, RejectsUnknownStateOnWire) {
    // DataCenter { Name: "dc" State: 77 }
    NKikimrBlobStorage::TDataCenterStates snapshot;
    ASSERT_TRUE(snapshot.ParseFromString(TString("\x0a\x06\x0a\x02" "dc" "\x10\x4d", 8)));
    EXPECT_FALSE(ParseDataCenterStates(snapshot).has_value());
}

TEST(DataCenterStates, ReadsPreviouslyStoredBscCommand) {
    // Wire format of the old BSC value: DataCenter { Name: "dc" State: EXCLUDED }.
    NKikimrBlobStorage::TDataCenterStates snapshot;
    ASSERT_TRUE(snapshot.ParseFromString(TString("\x0a\x06\x0a\x02" "dc" "\x10\x02", 8)));
    const auto states = ParseDataCenterStates(snapshot);
    ASSERT_TRUE(states.has_value());
    EXPECT_EQ(states->at("dc"), TDataCenterState::EXCLUDED);
}

TEST(FailRealmStates, RoleNamesRoundTrip) {
    NKikimrBlobStorage::TNodeWardenCache cache;
    ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(R"(
        ServiceSet { Groups { Rings { State: INCLUDED } Rings { State: EXCLUDED } Rings { State: RECOVERING } Rings {} } }
    )", &cache));
    const auto& group = cache.GetServiceSet().GetGroups(0);
    const TDataCenterState::EState expected[] = {TDataCenterState::INCLUDED, TDataCenterState::EXCLUDED, TDataCenterState::RECOVERING, TDataCenterState::INCLUDED};
    ASSERT_EQ(group.RingsSize(), std::size(expected));
    for (ui32 realm = 0; realm < std::size(expected); ++realm) {
        EXPECT_EQ(group.GetRings(realm).GetState(), expected[realm]);
    }
}

TEST(FailRealmStates, DefaultFieldsPreservePreviousWireFormat) {
    const TString cached = HexDecode(
        "0880808090081002180922270A0B0A090808100118E80720080A0B0A090807100118E80720070A0B0A090809100118E8072009"
        "22270A0B0A090801100118E80720010A0B0A090802100118E80720020A0B0A090803100118E8072003"
        "22270A0B0A090805100118E80720050A0B0A090806100118E80720060A0B0A090804100118E8072004"
        "3000380042004A005080808090085800621209A0878500001000011125000000000000006A182F6F6C61702D706572662F7961656D2D626173653A7373647001");
    const TString update = HexDecode(
        "0880808090081002180922290A0B0A090808100118E80720080A0B0A090807100118E80720070A0B0A090809100118E80720091000"
        "22290A0B0A090801100118E80720010A0B0A090802100118E80720020A0B0A090803100118E80720031000"
        "22290A0B0A090805100118E80720050A0B0A090806100118E80720060A0B0A090804100118E80720041000"
        "3000380042004A005080808090085800621209A0878500001000011125000000000000006A182F6F6C61702D706572662F7961656D2D626173653A7373647001B00100");
    NKikimrBlobStorage::TGroupInfo group;
    ASSERT_TRUE(group.ParseFromString(update));
    ASSERT_TRUE(ClearDefaultGroupStateFields(group));
    EXPECT_EQ(group.SerializeAsString(), cached);
    EXPECT_FALSE(ClearDefaultGroupStateFields(group));
    EXPECT_EQ(group.SerializeAsString(), cached);
}

TEST(FailRealmStates, NormalizationPreservesNonDefaultAndUnknownFields) {
    NKikimrBlobStorage::TGroupInfo group;
    ASSERT_TRUE(group.ParseFromString(HexDecode("B00163800607")));
    group.SetMirror3dcState(NKikimrBlobStorage::TGroupState::DC_FAILURE);
    group.AddRings()->SetState(TDataCenterState::LEAVING);
    group.AddRings()->SetState(TDataCenterState::RECOVERING);
    group.AddRings()->SetState(TDataCenterState::EXCLUDED);
    group.AddRings();
    const TString expected = group.SerializeAsString();
    group.MutableRings(3)->SetState(TDataCenterState::INCLUDED);
    ASSERT_TRUE(ClearDefaultGroupStateFields(group));
    EXPECT_EQ(group.SerializeAsString(), expected);
    EXPECT_FALSE(ClearDefaultGroupStateFields(group));
}

} // namespace
} // namespace NKikimr
