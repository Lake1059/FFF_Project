// Minimal parser-level tests for AvifItemProbe's iloc handling.
//
// The production probe is header-only in spirit but implemented in a .cpp that
// includes the kernel pch. Including the implementation keeps this test self
// contained: it exercises InspectBytes/InspectTailBytes without opening a real
// AVIF file, so iloc version/index/construction variants can be covered without
// rewriting mdat offsets in a fixture.
#include "3FP/Core/AvifItemProbe.cpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;

void Append(Bytes& out, const std::uint8_t* data, const std::size_t size) {
    out.insert(out.end(), data, data + size);
}
void Append(Bytes& out, const Bytes& data) {
    out.insert(out.end(), data.begin(), data.end());
}
void U8(Bytes& out, const std::uint8_t v) { out.push_back(v); }
void U16(Bytes& out, const std::uint16_t v) {
    U8(out, static_cast<std::uint8_t>(v >> 8));
    U8(out, static_cast<std::uint8_t>(v));
}
void U32(Bytes& out, const std::uint32_t v) {
    U8(out, static_cast<std::uint8_t>(v >> 24));
    U8(out, static_cast<std::uint8_t>(v >> 16));
    U8(out, static_cast<std::uint8_t>(v >> 8));
    U8(out, static_cast<std::uint8_t>(v));
}
Bytes Box(const char type[5], const Bytes& body) {
    Bytes out;
    U32(out, static_cast<std::uint32_t>(body.size() + 8));
    out.insert(out.end(), type, type + 4);
    Append(out, body.data(), body.size());
    return out;
}
Bytes FullBox(const char type[5], const std::uint8_t version, const std::uint32_t flags,
    const Bytes& body) {
    Bytes full;
    U8(full, version);
    U8(full, static_cast<std::uint8_t>(flags >> 16));
    U8(full, static_cast<std::uint8_t>(flags >> 8));
    U8(full, static_cast<std::uint8_t>(flags));
    Append(full, body.data(), body.size());
    return Box(type, full);
}

// One primary item, one ispe property, one ipma association. The iloc payload
// is supplied by the caller.
Bytes BuildAvif(const Bytes& ilocBody, const bool ilocAfterMdat = false) {
    Bytes ftyp;
    ftyp = Box("ftyp", Bytes{'a', 'v', 'i', 'f', 0, 0, 0, 0, 'a', 'v', 'i', 'f'});
    Bytes ispeBody;
    U32(ispeBody, 64); U32(ispeBody, 48);
    Bytes ipco = Box("ipco", FullBox("ispe", 0, 0, ispeBody));
    Bytes ipmaBody;
    U32(ipmaBody, 1);          // entry count
    U16(ipmaBody, 1);           // item id
    U8(ipmaBody, 1);            // association count
    U8(ipmaBody, 1);            // property index 1 == ispe
    Bytes iprpBody = ipco;
    Append(iprpBody, FullBox("ipma", 0, 0, ipmaBody));
    Bytes iprp = Box("iprp", iprpBody);
    Bytes pitmBody;
    U16(pitmBody, 1);
    Bytes metaBody;
    U32(metaBody, 0);           // meta is a full box; version/flags
    Append(metaBody, FullBox("pitm", 0, 0, pitmBody));
    Append(metaBody, iprp);
    if (!ilocAfterMdat) Append(metaBody, Box("iloc", ilocBody));
    Bytes file;
    Append(file, ftyp.data(), ftyp.size());
    if (ilocAfterMdat) {
        // A large mdat in front; the probe's prefix path intentionally fails and
        // the tail path must find meta from the type/size fields alone.
        Bytes mdatBody(512, 0x5A);
        Append(file, Box("mdat", mdatBody).data(), Box("mdat", mdatBody).size());
    }
    Bytes meta = Box("meta", metaBody);
    if (ilocAfterMdat) {
        // The tail path scans for the type; the meta box still needs a valid size.
        Append(metaBody, Box("iloc", ilocBody));
        meta = Box("meta", metaBody);
    }
    Append(file, meta.data(), meta.size());
    return file;
}

Bytes AppendIloc(const std::uint8_t version, const std::uint16_t sizes,
    const std::uint32_t itemCount, const std::uint32_t itemId,
    const std::uint16_t construction, const std::uint16_t dataReference,
    const std::uint8_t baseOffsetSize, const std::uint16_t extentCount,
    const std::uint8_t indexSize, const std::uint8_t offsetSize,
    const std::uint8_t lengthSize, const bool malformedTail = false) {
    Bytes body;
    U8(body, version); U8(body, 0); U16(body, 0); // version/flags (flags low 16)
    U16(body, sizes);
    if (version == 2) U32(body, itemCount); else U16(body, static_cast<std::uint16_t>(itemCount));
    if (version == 2) U32(body, itemId); else U16(body, static_cast<std::uint16_t>(itemId));
    if (version >= 1) U16(body, construction);
    U16(body, dataReference);
    if (baseOffsetSize != 0) U32(body, 0);
    U16(body, extentCount);
    if (malformedTail) return body;
    for (std::uint16_t i = 0; i < extentCount; ++i) {
        if (version >= 1 && indexSize != 0) U8(body, static_cast<std::uint8_t>(i));
        if (offsetSize == 4) U32(body, 1000u + i); else if (offsetSize == 8) { U32(body, 0); U32(body, 1000u + i); }
        if (lengthSize == 4) U32(body, 200u + i); else if (lengthSize == 8) { U32(body, 0); U32(body, 200u + i); }
    }
    return body;
}

int Check(const char* name, const Bytes& file, const bool expectValid, const bool expectIloc,
    const int expectExtents, const int expectConstruction, const int expectDataReference,
    const bool tail = false) {
    AvifItemInfo info; std::string detail;
    bool ok = tail ? AvifItemProbe::InspectTailBytes(file.data(), file.size(), info, detail)
                   : AvifItemProbe::InspectBytes(file.data(), file.size(), info, detail);
    if (ok != expectValid || info.valid != expectValid) {
        std::printf("FAIL %s: ok=%d valid=%d detail=%s\n", name, ok ? 1 : 0,
            info.valid ? 1 : 0, detail.c_str());
        return 1;
    }
    if (!expectValid) { std::printf("PASS %s (refused as expected: %s)\n", name, detail.c_str()); return 0; }
    if (info.hasIloc != expectIloc || info.extentCount != expectExtents ||
        info.constructionMethod != expectConstruction ||
        info.dataReferenceIndex != expectDataReference) {
        std::printf("FAIL %s: iloc=%d extents=%d cm=%d dref=%d (want %d/%d/%d/%d) detail=%s\n", name,
            info.hasIloc ? 1 : 0, info.extentCount, info.constructionMethod,
            info.dataReferenceIndex, expectIloc ? 1 : 0, expectExtents,
            expectConstruction, expectDataReference, detail.c_str());
        return 1;
    }
    std::printf("PASS %s: extents=%d cm=%d dref=%d\n", name, info.extentCount,
        info.constructionMethod, info.dataReferenceIndex);
    return 0;
}

} // namespace

int main() {
    int bad = 0;
    // version 0, one plain file-offset extent: the single-extent fast path.
    bad += Check("v0-one-extent", BuildAvif(AppendIloc(0, 0x4400, 1, 1, 0, 0, 0, 1, 0, 4, 4)), true, true, 1, 0, 0);
    // version 1 (construction method field present); indexSize 1 with two extents.
    bad += Check("v1-index1-two-extents", BuildAvif(AppendIloc(1, 0x4401, 1, 1, 0, 0, 0, 2, 1, 4, 4)), true, true, 2, 0, 0);
    // version 2 uses 32-bit item ids and item count.
    bad += Check("v2-one-extent", BuildAvif(AppendIloc(2, 0x4400, 1, 1, 0, 0, 0, 1, 0, 4, 4)), true, true, 1, 0, 0);
    // construction_method=1 (idat) must keep the repair path.
    bad += Check("v1-construction1", BuildAvif(AppendIloc(1, 0x4400, 1, 1, 1, 0, 0, 1, 0, 4, 4)), true, true, 1, 1, 0);
    // External data reference must keep the repair path.
    bad += Check("v0-data-reference2", BuildAvif(AppendIloc(0, 0x4400, 1, 1, 0, 2, 0, 1, 0, 4, 4)), true, true, 1, 0, 2);
    // Version 3 is unsupported: parse must fail closed, not accept a bogus extent.
    bad += Check("v3-unsupported", BuildAvif(AppendIloc(3, 0x4400, 1, 1, 0, 0, 0, 1, 0, 4, 4)), true, false, -1, -1, -1);
    // Truncated extent body: ParseIloc fails, but the item itself remains usable.
    bad += Check("v0-truncated-extent", BuildAvif(AppendIloc(0, 0x4400, 1, 1, 0, 0, 0, 1, 0, 4, 4, true)), true, false, -1, -1, -1);
    // Tail path: an mdat larger than the prefix, with meta after it.
    bad += Check("tail-meta-after-mdat", BuildAvif(AppendIloc(0, 0x4400, 1, 1, 0, 0, 0, 1, 0, 4, 4), true), true, true, 1, 0, 0, true);
    std::printf("avif_probe_test: %s (%d failures)\n", bad == 0 ? "PASS" : "FAIL", bad);
    return bad == 0 ? 0 : 1;
}
