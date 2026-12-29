#include "header.h"

#include <ydb/core/formats/arrow/serializer/abstract.h>

#include <ydb/library/formats/arrow/validation/validation.h>

#include <limits>

namespace NKikimr::NArrow::NAccessor::NSubColumns {

TConclusion<TSubColumnsHeader> TSubColumnsHeader::BuildFromMetadata(
    std::shared_ptr<const TSubColumnsAccessorData> metadata, const ui64 payloadSize) {
    if (!metadata || !metadata->GetPathNames()) {
        return TConclusionStatus::Fail("SubColumns V2 path names must be loaded before planning reads");
    }
    if (metadata->GetLayoutStatus().IsFail()) {
        return metadata->GetLayoutStatus();
    }
    if (payloadSize > std::numeric_limits<ui32>::max()) {
        return TConclusionStatus::Fail("SubColumns V2 chunk exceeds maximum blob range size");
    }
    auto result = BuildEmpty();
    result.Metadata = std::move(metadata);
    const auto& paths = *result.Metadata->GetPathNames();
    const size_t pathsCount = paths.KeyPaths.size() + paths.OtherPaths.size();
    const ui32 offset = result.Metadata->GetKeyOffsets().back();
    if (offset > payloadSize) {
        return TConclusionStatus::Fail("SubColumns V2 key payload size exceeds chunk size");
    }
    if (!paths.OtherPaths.empty() || (!pathsCount && payloadSize)) {
        const ui32 othersSize = payloadSize - offset;
        if (othersSize <= sizeof(ui32)) {
            return TConclusionStatus::Fail("SubColumns V2 others payload is missing or truncated");
        }
        result.OthersRange = NV2::TPayloadRange{ static_cast<ui32>(offset), othersSize };
    } else if (offset != payloadSize) {
        return TConclusionStatus::Fail("SubColumns V2 chunk has trailing bytes without others paths");
    }
    result.ColumnStats = TDictStats(std::shared_ptr<const std::vector<TString>>(result.Metadata, &paths.KeyPaths));
    result.OtherStats = TDictStats(std::shared_ptr<const std::vector<TString>>(result.Metadata, &paths.OtherPaths));
    return result;
}

bool TSubColumnsHeader::IsSubColumnsV2() const {
    return bool(Metadata);
}

TReadRange TSubColumnsHeader::GetPayloadRange(const ui32 index, const bool isColumn) const {
    if (!Metadata) {
        return isColumn ? GetColumnReadRange(index) : GetOthersReadRange();
    }
    if (!isColumn && !OthersRange) {
        return TReadRange(0, 0);
    }
    if (isColumn) {
        const auto& offsets = Metadata->GetKeyOffsets();
        YDB_LOG_ENSURE(index + ui64(1) < offsets.size());
        return TReadRange(offsets[index], offsets[index + 1] - offsets[index]);
    }
    return TReadRange(OthersRange->Offset, OthersRange->Size);
}

const NV2::TSubColumnPayloadHeader& TSubColumnsHeader::GetColumnPayloadHeader(const ui32 index) const {
    const auto it = ColumnPayloadHeaders.find(index);
    YDB_LOG_ENSURE(it != ColumnPayloadHeaders.end());
    return it->second;
}

ui32 TSubColumnsHeader::GetColumnBlobSize(const ui32 index) const {
    return Metadata ? GetColumnPayloadHeader(index).BodyRange.Size : AddressesProto.GetKeyColumns(index).GetSize();
}

std::shared_ptr<IAdditionalAccessorData> TSubColumnsHeader::GetColumnAdditionalData(const ui32 index) const {
    if (!Metadata) {
        return BuildAdditionalAccessorData(AddressesProto.GetKeyColumns(index).GetAdditionalAccessorData());
    }
    const auto& proto = GetColumnPayloadHeader(index).Proto;
    if (proto.HasDictionary()) {
        return std::make_shared<TDictionaryAccessorData>(proto.GetDictionary().GetDictionaryBlobSize(),
            proto.GetDictionary().GetPositionsBlobSize());
    }
    return std::make_shared<TEmptyAdditionalData>();
}

TReadRange TSubColumnsHeader::GetPayloadBodyRange(const ui32 index, const bool isColumn) const {
    const auto range = GetPayloadRange(index, isColumn);
    if (!range.GetSize()) {
        return range;
    }
    YDB_LOG_ENSURE(isColumn || OthersBodyRange);
    const auto& body = isColumn ? GetColumnPayloadHeader(index).BodyRange : *OthersBodyRange;
    return TReadRange(range.GetOffset() + body.Offset, body.Size);
}

TConclusionStatus TSubColumnsHeader::ReadPayloadHeader(
    const bool isColumn, const ui32 index, const TStringBuf prefix, const ui32 recordsCount) {
    YDB_LOG_ENSURE(Metadata);
    const auto range = GetPayloadRange(index, isColumn);
    if (isColumn) {
        auto header = NV2::TSubColumnPayloadHeader::ReadHeader(prefix, range.GetSize(), recordsCount);
        if (header.IsFail()) {
            return header;
        }
        auto value = header.DetachResult();
        ColumnStats.SetStats(index, value.Proto.GetRecordsCount(), value.Proto.GetRawBytes(), value.Constructor->GetType(),
            static_cast<EValueType>(value.Proto.GetValueType()));
        auto& current = ColumnPayloadHeaders[index];
        HeaderSize -= current.BodyRange.Offset;
        ColumnsSize -= current.BodyRange.Size;
        current = std::move(value);
        HeaderSize += current.BodyRange.Offset;
        ColumnsSize += current.BodyRange.Size;
    } else {
        auto header = NV2::TOthersPayloadHeader::ReadHeader(prefix, range.GetSize(), recordsCount, Metadata->GetPathNames()->OtherPaths.size());
        if (header.IsFail()) {
            return header;
        }
        const auto& proto = header->Proto;
        for (ui32 i = 0; i < OtherStats.GetColumnsCount(); ++i) {
            const auto& stats = proto.GetPathStats(i);
            OtherStats.SetStats(i, stats.GetRecordsCount(), stats.GetRawBytes(), IChunkedArray::EType::Array, EValueType::BinaryJson);
        }
        AddressesProto.SetOtherRecordsCount(proto.GetRecordsCount());
        AddressesProto.ClearOtherColumns();
        AddressesProto.AddOtherColumns()->SetSize(proto.GetRecordIndicesSize());
        AddressesProto.AddOtherColumns()->SetSize(proto.GetKeysSize());
        AddressesProto.AddOtherColumns()->SetSize(proto.GetValuesSize());
        if (OthersBodyRange) {
            HeaderSize -= OthersBodyRange->Offset;
        }
        OthersBodyRange = header->BodyRange;
        HeaderSize += OthersBodyRange->Offset;
        OthersSize = OthersBodyRange->Size;
    }
    return TConclusionStatus::Success();
}

TConclusion<TSubColumnsHeader> TSubColumnsHeader::ReadHeader(const TString& originalData, const TChunkConstructionData& externalInfo) {
    if (auto metadata = std::dynamic_pointer_cast<const TSubColumnsAccessorData>(externalInfo.GetAdditionalAccessorData())) {
        auto header = BuildFromMetadata(std::move(metadata), originalData.size());
        if (header.IsFail()) {
            return header;
        }
        auto read = [&](const bool isColumn, const ui32 index) {
            const auto range = header->GetPayloadRange(index, isColumn);
            return header->ReadPayloadHeader(isColumn, index,
                TStringBuf(originalData.data() + range.GetOffset(), range.GetSize()), externalInfo.GetRecordsCount());
        };
        for (ui32 i = 0; i < header->ColumnStats.GetColumnsCount(); ++i) {
            if (auto status = read(true, i); status.IsFail()) {
                return status;
            }
        }
        if (header->OthersRange) {
            if (auto status = read(false, 0); status.IsFail()) {
                return status;
            }
        }
        return header;
    }
    TStringInput si(originalData);
    ui32 protoSize;
    si.Read(&protoSize, sizeof(protoSize));
    ui32 currentIndex = sizeof(protoSize);
    NKikimrArrowAccessorProto::TSubColumnsAccessor proto;
    if (!proto.ParseFromArray(originalData.data() + currentIndex, protoSize)) {
        return TConclusionStatus::Fail("cannot parse proto");
    }
    currentIndex += protoSize;
    TDictStats columnStats = [&]() {
        if (proto.GetColumnStatsSize()) {
            return TDictStats::DeserializeFromBlob(TString(originalData.data() + currentIndex, proto.GetColumnStatsSize()));
        } else {
            return TDictStats::BuildEmpty();
        }
    }();
    currentIndex += proto.GetColumnStatsSize();
    TDictStats otherStats = [&]() {
        if (proto.GetOtherStatsSize()) {
            return TDictStats::DeserializeFromBlob(TString(originalData.data() + currentIndex, proto.GetOtherStatsSize()));
        } else {
            return TDictStats::BuildEmpty();
        }
    }();
    currentIndex += proto.GetOtherStatsSize();
    if (columnStats.GetColumnsCount() != static_cast<ui32>(proto.KeyColumnsSize())) {
        return TConclusionStatus::Fail("SubColumns key statistics count does not match columns count");
    }
    return TSubColumnsHeader(std::move(columnStats), std::move(otherStats), std::move(proto), currentIndex);
}

}   // namespace NKikimr::NArrow::NAccessor::NSubColumns
