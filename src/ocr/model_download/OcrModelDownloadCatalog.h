#pragma once

#include "OcrModelDownloadTypes.h"

#include <string>
#include <vector>

const std::vector<OcrModelBundleSpec>& OcrModelDownloadCatalog();
const OcrModelBundleSpec* OcrModelDownloadFindBundle(OcrModelBundleId id);
const OcrModelBundleSpec* OcrModelDownloadFindBundle(const std::wstring& stableId);
// Returns dependencies first followed by `id`, deduplicated.
std::vector<const OcrModelBundleSpec*> OcrModelDownloadResolveBundleChain(OcrModelBundleId id);
// Total bytes including requiredDependencies (deduplicated).
std::uint64_t OcrModelDownloadBundleBytes(const OcrModelBundleSpec& bundle);
// Direct artifact bytes owned by `bundle` only (excluding dependencies).
std::uint64_t OcrModelDownloadBundleOwnBytes(const OcrModelBundleSpec& bundle);
bool OcrModelDownloadValidateCatalog(std::wstring& error);
OcrModelInstallResult OcrModelDownloadBuildInstallResult(
    OcrModelBundleId bundle,
    const std::wstring& modelRoot);

