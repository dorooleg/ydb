#include <ydb/core/formats/arrow/accessor/sub_columns/constructor.h>
#include <ydb/core/formats/arrow/accessor/sub_columns/direct_builder.h>
#include <ydb/core/formats/arrow/accessor/sub_columns/header.h>
#include <ydb/core/formats/arrow/accessor/sub_columns/layout.h>
#include <ydb/core/formats/arrow/accessor/sub_columns/request.h>
#include <ydb/core/formats/arrow/accessor/sub_columns/ut_common/ut_helpers.h>
#include <ydb/core/formats/arrow/serializer/abstract.h>

#include <library/cpp/testing/unittest/registar.h>
#include <util/system/env.h>

#include <chrono>

namespace NKikimr::NArrow::NAccessor::NSubColumns {
namespace {

using TEncoding = IChunkedArray::EType;
using TValues = std::vector<std::pair<ui32, TString>>;

constexpr ui32 Rows = 5;
const TString ColumnPath = "\"path_stored_only_in_the_global_dictionary\"";

TChunkConstructionData Context() {
    return TChunkConstructionData(Rows, nullptr, arrow::binary(), NSerialization::TSerializerContainer::GetDefaultSerializer());
}

NBinaryJson::TBinaryJson BinaryJson(const TString& json) {
    auto encoded = NBinaryJson::SerializeToBinaryJson(json);
    UNIT_ASSERT(std::holds_alternative<NBinaryJson::TBinaryJson>(encoded));
    return std::get<NBinaryJson::TBinaryJson>(std::move(encoded));
}

TColumnsData MakeColumn(const EValueType type, const TEncoding encoding, const TValues& values) {
    TColumnElements column(ColumnPath);
    for (const auto& [row, json] : values) {
        column.AddData(BinaryJson(json), row);
    }
    switch (encoding) {
        case TEncoding::Array:
            column.BuildPlainAccessor(Rows, type);
            break;
        case TEncoding::SparsedArray:
            column.BuildSparsedAccessor(Rows, type);
            break;
        case TEncoding::Dictionary:
            column.BuildDictionaryAccessor(Rows, type);
            break;
        default:
            UNIT_FAIL("Unexpected fixture encoding");
    }
    TDictStats::TBuilder builder;
    builder.Add(ColumnPath, values.size(), column.GetDataSize(), encoding, type);
    auto stats = builder.Finish();
    return TColumnsData(stats, std::make_shared<TGeneralContainer>(stats.BuildColumnsSchema(), std::vector{ column.GetAccessorVerified() }));
}

std::shared_ptr<TSubColumnsArray> MakeMixedArray(const TSettings& settings, const TEncoding encoding = TEncoding::Array) {
    auto columns = MakeColumn(EValueType::String, encoding, { { 0, R"("alpha")" }, { 2, R"("")" }, { 4, R"("beta")" } });
    const auto first = BinaryJson(R"("other")");
    const auto second = BinaryJson(R"({"nested":7})");
    TDictStats::TBuilder stats;
    stats.Add(TString(R"("a")"), 1, first.size(), TEncoding::Array, EValueType::BinaryJson);
    stats.Add(TString(R"("z")"), 1, second.size(), TEncoding::Array, EValueType::BinaryJson);
    TOthersData::TBuilderWithStats builder;
    builder.Add(0, 0, std::string_view(first.data(), first.size()));
    builder.Add(3, 1, std::string_view(second.data(), second.size()));
    return std::make_shared<TSubColumnsArray>(
        std::move(columns), builder.Finish(TOthersData::TFinishContext(stats.Finish())), arrow::binary(), Rows, settings);
}

}

Y_UNIT_TEST_SUITE(TSubColumnsV2Writer) {
    Y_UNIT_TEST(SelectiveHeaderPreparation) {
        NKikimrArrowAccessorProto::TSubColumnPayloadHeader payloadProto;
        payloadProto.SetRecordsCount(1);
        payloadProto.SetRawBytes(8);
        payloadProto.SetValueType(static_cast<ui32>(EValueType::Double));
        payloadProto.MutablePlain();
        const TString protoBytes = payloadProto.SerializeAsString();
        TString payload;
        for (ui32 i = 0; i < sizeof(ui32); ++i) {
            payload.append(1, static_cast<char>(protoBytes.size() >> (i * 8)));
        }
        payload += protoBytes;
        payload += TString(8, '\0');
        const ui32 repetitions = GetEnv("SUBCOLUMNS_HEADER_BENCHMARK").empty() ? 1 : 1000;
        for (const ui32 count : { 100, 1000, 10000 }) {
            NKikimrArrowAccessorProto::TSubColumnsAccessorData proto;
            proto.SetDictionaryId(1);
            TSubColumnsAccessorData::TPathNames names;
            for (ui32 i = 0; i < count; ++i) {
                names.KeyPaths.emplace_back(TStringBuilder() << "\"field_" << 100000 + i << "\"");
                auto* key = proto.AddKeySubColumns();
                key->SetGlobalPathId(i + 1);
                key->SetSize(payload.size());
            }
            const TString name = names.KeyPaths.back();
            const auto metadata = std::make_shared<TSubColumnsAccessorData>(std::move(proto), std::move(names));
            std::chrono::nanoseconds planning{}, restoring{};
            for (ui32 repetition = 0; repetition < repetitions; ++repetition) {
                const auto started = std::chrono::steady_clock::now();
                auto initial = TSubColumnsHeader::BuildFromMetadata(metadata, count * payload.size()).DetachResult();
                const auto index = initial.GetColumnStats().GetExactKeyIndexOptional(name);
                const auto planned = std::chrono::steady_clock::now();
                UNIT_ASSERT(index && *index == count - 1);
                auto restored = initial;
                const auto status = restored.ReadPayloadHeader(true, *index, payload, 1);
                const auto finished = std::chrono::steady_clock::now();
                planning += planned - started;
                restoring += finished - planned;
                UNIT_ASSERT_C(status.IsSuccess(), status.GetErrorMessage());
                UNIT_ASSERT(!initial.GetColumnStats().HasStats(*index));
                UNIT_ASSERT(!restored.GetColumnStats().HasStats(0));
                UNIT_ASSERT_VALUES_EQUAL(restored.GetColumnStats().GetColumnSize(*index), 8);
                UNIT_ASSERT(restored.GetColumnStats().GetValueType(*index) == EValueType::Double);
                UNIT_ASSERT_VALUES_EQUAL(restored.GetPayloadRange(*index, true).GetOffset(), *index * payload.size());
                if (!repetition) {
                    auto next = restored;
                    UNIT_ASSERT(next.ReadPayloadHeader(true, 0, payload, 1).IsSuccess());
                    UNIT_ASSERT(!restored.GetColumnStats().HasStats(0));
                    UNIT_ASSERT(next.GetColumnStats().HasStats(*index));
                    UNIT_ASSERT_VALUES_EQUAL(next.GetColumnsSize(), 16);
                    UNIT_ASSERT(next.ReadPayloadHeader(true, 0, payload, 1).IsSuccess());
                    UNIT_ASSERT_VALUES_EQUAL(next.GetColumnsSize(), 16);
                }
            }
            if (repetitions > 1) {
                Cerr << "header_benchmark paths=" << count << " plan_ns=" << planning.count() / repetitions
                     << " restore_ns=" << restoring.count() / repetitions << Endl;
            }
        }
    }

    Y_UNIT_TEST(CachedLayoutValidation) {
        NKikimrArrowAccessorProto::TSubColumnsAccessorData proto;
        proto.SetDictionaryId(1);
        for (ui32 i = 0; i < 2; ++i) {
            auto* key = proto.AddKeySubColumns();
            key->SetGlobalPathId(i + 1);
            key->SetSize(20);
        }
        proto.AddOtherSubColumns()->SetGlobalPathId(3);
        const TSubColumnsAccessorData::TPathNames names{ { R"("a")", R"("b")" }, { R"("z")" } };
        const auto metadata = std::make_shared<TSubColumnsAccessorData>(proto, names);
        UNIT_ASSERT(metadata->GetLayoutStatus().IsSuccess());
        for (const ui32 size : { 0, 39, 40, 44 }) {
            UNIT_ASSERT(TSubColumnsHeader::BuildFromMetadata(metadata, size).IsFail());
        }
        auto header = TSubColumnsHeader::BuildFromMetadata(metadata, 60).DetachResult();
        UNIT_ASSERT_VALUES_EQUAL(header.GetPayloadRange(1, true).GetOffset(), 20);
        UNIT_ASSERT_VALUES_EQUAL(header.GetPayloadRange(0, false).GetOffset(), 40);
        UNIT_ASSERT_VALUES_EQUAL(header.GetPayloadRange(0, false).GetSize(), 20);
        auto checkInvalid = [&](auto corrupt) {
            auto invalidProto = proto;
            auto invalidNames = names;
            corrupt(invalidProto, invalidNames);
            const auto invalid = std::make_shared<TSubColumnsAccessorData>(std::move(invalidProto), std::move(invalidNames));
            UNIT_ASSERT(invalid->GetLayoutStatus().IsFail());
            UNIT_ASSERT(TSubColumnsHeader::BuildFromMetadata(invalid, 60).IsFail());
        };
        checkInvalid([](auto& p, auto&) { p.SetFormatVersion(2); });
        checkInvalid([](auto& p, auto&) { p.ClearDictionaryId(); });
        checkInvalid([](auto& p, auto&) { p.MutableKeySubColumns(0)->SetGlobalPathId(0); });
        checkInvalid([](auto& p, auto&) { p.MutableOtherSubColumns(0)->SetGlobalPathId(1); });
        checkInvalid([](auto&, auto& n) { std::swap(n.KeyPaths[0], n.KeyPaths[1]); });
        checkInvalid([](auto&, auto& n) { n.OtherPaths[0] = n.KeyPaths[0]; });
        checkInvalid([](auto& p, auto&) { p.MutableKeySubColumns(0)->SetSize(4); });
        checkInvalid([](auto& p, auto&) { p.MutableKeySubColumns(0)->SetSize(Max<ui32>()); });
        const auto missingNames = std::make_shared<TSubColumnsAccessorData>(proto);
        UNIT_ASSERT(TSubColumnsHeader::BuildFromMetadata(missingNames, 60).IsFail());
        const auto empty = std::make_shared<TSubColumnsAccessorData>(
            NKikimrArrowAccessorProto::TSubColumnsAccessorData(), TSubColumnsAccessorData::TPathNames());
        UNIT_ASSERT(TSubColumnsHeader::BuildFromMetadata(empty, 0).IsSuccess());
        UNIT_ASSERT(TSubColumnsHeader::BuildFromMetadata(empty, 4).IsFail());
        UNIT_ASSERT_VALUES_EQUAL(TSubColumnsHeader::BuildFromMetadata(empty, 20)->GetPayloadRange(0, false).GetSize(), 20);
    }

    Y_UNIT_TEST(KeyAndOthersRoundtrip) {
        for (const auto encoding : { TEncoding::Array, TEncoding::SparsedArray, TEncoding::Dictionary }) {
            for (const ui32 dense : { 0, 1 }) {
                TSettings settings;
                settings.SetFormatVersion(2);
                settings.SetDenseEncodingVersion(dense);
                const TConstructor constructor(settings);
                const auto array = MakeMixedArray(settings, encoding);
                const auto expected = NTesting::PrintBinaryJsons(array->GetChunkedArray());
                const auto serialized = constructor.SerializeToBlobAndMeta(array, Context());
                const auto pending = std::dynamic_pointer_cast<TSubColumnsAccessorData>(serialized.Meta);
                UNIT_ASSERT(pending && pending->IsDictionaryPending());
                const auto request = pending->GetDictionaryRequest();
                UNIT_ASSERT(request);
                UNIT_ASSERT(request->Values == std::vector<TString>({ ColumnPath, R"("a")", R"("z")" }));
                for (const auto& path : request->Values) {
                    UNIT_ASSERT_VALUES_EQUAL(serialized.Blob.find(path), TString::npos);
                }
                const auto local = constructor.DeserializeFromString(serialized.Blob, Context().WithAdditionalAccessorData(pending));
                UNIT_ASSERT_C(local.IsSuccess(), local.GetErrorMessage());
                UNIT_ASSERT_VALUES_EQUAL(NTesting::PrintBinaryJsons((*local)->GetChunkedArray()), expected);

                const ui64 dictionaryId = (ui64(1) << 40) + 1;
                const auto bound = pending->BindDictionary(dictionaryId, { 103, 101, 102 });
                UNIT_ASSERT(std::dynamic_pointer_cast<TSubColumnsAccessorData>(bound)->GetPathNames());
                const auto proto = bound->SerializeToProto();
                UNIT_ASSERT(proto && proto->HasSubColumnsAccessorData());
                auto persisted = std::dynamic_pointer_cast<TSubColumnsAccessorData>(BuildAdditionalAccessorData(*proto));
                UNIT_ASSERT(persisted && !persisted->GetPathNames() && !persisted->IsDictionaryPending());
                UNIT_ASSERT_VALUES_EQUAL(persisted->GetProto().GetDictionaryId(), dictionaryId);
                UNIT_ASSERT_VALUES_EQUAL(persisted->GetProto().GetKeySubColumns(0).GetGlobalPathId(), 103);
                UNIT_ASSERT_VALUES_EQUAL(persisted->GetProto().GetOtherSubColumns(0).GetGlobalPathId(), 101);
                UNIT_ASSERT_VALUES_EQUAL(persisted->GetProto().GetOtherSubColumns(1).GetGlobalPathId(), 102);
                persisted->FillPathNames(*pending->GetPathNames());
                const auto context = Context().WithAdditionalAccessorData(persisted);
                const auto restored = constructor.DeserializeFromString(serialized.Blob, context);
                UNIT_ASSERT_C(restored.IsSuccess(), restored.GetErrorMessage());
                UNIT_ASSERT_VALUES_EQUAL(NTesting::PrintBinaryJsons((*restored)->GetChunkedArray()), expected);
                UNIT_ASSERT(constructor.DeserializeFromString(serialized.Blob.substr(1), context).IsFail());

                const auto layout = TSubColumnsHeader::BuildFromMetadata(persisted, serialized.Blob.size());
                UNIT_ASSERT_C(layout.IsSuccess(), layout.GetErrorMessage());
                const auto range = layout->GetPayloadRange(0, true);
                const auto header = NV2::TSubColumnPayloadHeader::ReadHeader(
                    TStringBuf(serialized.Blob.data() + range.GetOffset(), range.GetSize()), range.GetSize(), Rows);
                UNIT_ASSERT_C(header.IsSuccess(), header.GetErrorMessage());
                UNIT_ASSERT_VALUES_EQUAL(header->Proto.GetRecordsCount(), 3);
                UNIT_ASSERT_VALUES_EQUAL(header->Proto.GetValueType(), static_cast<ui32>(EValueType::String));
                UNIT_ASSERT_VALUES_EQUAL(header->Proto.GetDenseEncodingVersion(), encoding == TEncoding::SparsedArray ? 0 : dense);
                const auto othersRange = layout->GetPayloadRange(0, false);
                UNIT_ASSERT(othersRange.GetSize());
                UNIT_ASSERT_VALUES_EQUAL(range.GetOffset() + range.GetSize(), othersRange.GetOffset());
                UNIT_ASSERT_VALUES_EQUAL(othersRange.GetOffset() + othersRange.GetSize(), serialized.Blob.size());
                auto selected = *layout;
                const TStringBuf othersPayload(serialized.Blob.data() + othersRange.GetOffset(), othersRange.GetSize());
                UNIT_ASSERT(selected.ReadPayloadHeader(false, 0, othersPayload, Rows).IsSuccess());
                UNIT_ASSERT(!selected.GetColumnStats().HasStats(0));
                UNIT_ASSERT(!layout->GetOtherStats().HasStats(0));
                UNIT_ASSERT_VALUES_EQUAL(selected.GetOtherStats().GetColumnNameString(1), R"("z")");
                UNIT_ASSERT_VALUES_EQUAL(selected.GetOtherStats().GetColumnRecordsCount(1), 1);
                const auto headerSize = selected.GetHeaderSize();
                UNIT_ASSERT(selected.ReadPayloadHeader(false, 0, othersPayload, Rows).IsSuccess());
                UNIT_ASSERT_VALUES_EQUAL(selected.GetHeaderSize(), headerSize);
                UNIT_ASSERT_VALUES_EQUAL(selected.GetOthersAddressesProto().OtherColumnsSize(), 3);
                UNIT_ASSERT_VALUES_EQUAL(selected.GetOtherStats().SerializeAsString(nullptr),
                    array->GetOthersData().GetStats().SerializeAsString(nullptr));
                const auto others = std::static_pointer_cast<TSubColumnsArray>(*restored)->GetOthersData().BuildIterator();
                UNIT_ASSERT(others.IsValid());
                UNIT_ASSERT_VALUES_EQUAL(others.GetRecordIndex(), 0);
                UNIT_ASSERT_VALUES_EQUAL(others.GetKeyIndex(), 0);

                settings.SetFormatVersion(1);
                const TConstructor v1(settings);
                const auto converted = v1.SerializeToBlobAndMeta(*restored, Context());
                UNIT_ASSERT(!std::dynamic_pointer_cast<TSubColumnsAccessorData>(converted.Meta));
                const auto readV1 = v1.DeserializeFromString(converted.Blob, Context());
                UNIT_ASSERT_C(readV1.IsSuccess(), readV1.GetErrorMessage());
                UNIT_ASSERT_VALUES_EQUAL(NTesting::PrintBinaryJsons((*readV1)->GetChunkedArray()), expected);
            }
        }
    }

    Y_UNIT_TEST(FormatVersionRequestRoundtrip) {
        for (const auto version : { std::optional<ui32>(), std::optional<ui32>(1), std::optional<ui32>(2) }) {
            THashMap<TString, TString> parameters = {
                { "DATA_ACCESSOR_CONSTRUCTOR.CLASS_NAME", TRequestedConstuctor::GetClassNameStatic() },
            };
            if (version) {
                parameters.emplace("FORMAT_VERSION", ToString(*version));
            }
            NYql::TFeaturesExtractor features(std::move(parameters), {});
            TRequestedConstructorContainer requested;
            const auto status = requested.DeserializeFromRequest(features);
            UNIT_ASSERT_C(status.IsSuccess(), status.GetErrorMessage());
            UNIT_ASSERT(features.IsFinished());
            TRequestedConstructorContainer restoredRequest;
            UNIT_ASSERT(restoredRequest.DeserializeFromProto(requested.SerializeToProto()));
            const auto built = restoredRequest->BuildConstructor();
            UNIT_ASSERT_C(built.IsSuccess(), built.GetErrorMessage());
            TConstructorContainer restored;
            UNIT_ASSERT(restored.DeserializeFromProto(built->SerializeToProto()));
            const auto settings = restored.SerializeToProto().GetSubColumns().GetSettings();
            UNIT_ASSERT_VALUES_EQUAL(settings.HasFormatVersion(), version.has_value());
            UNIT_ASSERT_VALUES_EQUAL(settings.GetFormatVersion(), version.value_or(1));
        }
        for (const TString version : { "0", "3" }) {
            NYql::TFeaturesExtractor features(THashMap<TString, TString>{
                                                  { "DATA_ACCESSOR_CONSTRUCTOR.CLASS_NAME", TRequestedConstuctor::GetClassNameStatic() },
                                                  { "FORMAT_VERSION", version },
                                              },
                {});
            TRequestedConstructorContainer requested;
            UNIT_ASSERT(requested.DeserializeFromRequest(features).IsFail());
        }
    }
}

}
