#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace darkfield {

/// §9 未決 1 的傾向：`file` 一律是解析後的絕對路徑，與呼叫端傳的是相對還是
/// 絕對路徑無關。
///
/// ⚠ 這裡**不能**靠 `SourceManager::setDisableProximatePaths(true)` 解決
/// （曾經以為靠內部的 `weakly_canonical` 就自動處理好了，實測證偽，見修復輪
/// 2026-09 #1）。真正的成因：`SourceManager::cacheBuffer`
/// （third_party/slang/source/text/SourceManager.cpp:697-700）預設用
/// `fs::proximate(path)` 算**顯示用**的檔名，`weakly_canonical` 只用在內部查找
/// 用的 `absPath`，兩者是分開的兩段路徑計算。而 `setDisableProximatePaths(true)`
/// 看似是對的開關，但它同時關掉 `openCached` 那段的 `weakly_canonical`
/// （SourceManager.cpp:656-662），退化成直接用呼叫端給的原始路徑當檔名 ——
/// 對相對路徑輸入完全沒解析，對絕對路徑輸入也只留檔名（`path.filename()`），
/// 兩者都不是我們要的「解析後的絕對路徑」。
///
/// 因此改在渲染層自己收尾：`SourceManager::getFileName()` 回傳的名稱不論是
/// proximate（相對於目前工作目錄）還是原始輸入，用 `fs::absolute()` 重新相對
/// 目前工作目錄組回絕對路徑 —— 這與 `fs::proximate` 互為逆運算，且編譯與渲染
/// 在同一個行程內完成，過程中工作目錄不會變。
inline std::string resolveAbsoluteFileName(std::string_view rawFileName) {
    if (rawFileName.empty())
        return std::string(rawFileName);

    std::error_code ec;
    std::filesystem::path absolute =
        std::filesystem::absolute(std::filesystem::path(rawFileName), ec);
    if (ec)
        return std::string(rawFileName);

    return absolute.lexically_normal().string();
}

/// 把路徑正規化成「解析後、且解開 symlink 的絕對路徑」，供 URI ↔ 路徑對照用
/// （`Analyzer` 的 `uriByPath`／`openFiles` 鍵、`LspDiagnostics` 的檔案對應，設計稿 08 §2.2）。
///
/// 先 `weakly_canonical`：slang 的 `cacheBuffer` 用 `fs::proximate` 算檔名時會解開 symlink
/// （third_party/slang/source/text/SourceManager.cpp:697-700），這裡不解開的話，路徑經過
/// symlink 時（macOS 的 /var → /private/var）兩邊永遠對不上（`69b8760` 修過的同一個坑）。
inline std::string weaklyCanonicalAbsolute(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    return resolveAbsoluteFileName((ec ? path : canonical).string());
}

} // namespace darkfield
