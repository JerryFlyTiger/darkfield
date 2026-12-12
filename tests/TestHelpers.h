#pragma once

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "slang/ast/Compilation.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/util/Bag.h"
#include "slang/text/SourceManager.h"
#include "slang/syntax/SyntaxTree.h"

namespace darkfield::test {

/// 最小的 uvm_config_db 樁，簽章與 1800.2 一致
/// （uvm_config_db.svh:80-87 與 :121-144）。
///
/// 刻意不直接吃 third_party/uvm：那會讓每個單元測試都付出完整 UVM 的
/// 編譯成本，而本檢查只依賴 set/get 的形狀。對真實 UVM 的驗證另以
/// 整合測試處理。
inline constexpr std::string_view ConfigDbStub = R"sv(
package uvm_pkg;
  class uvm_component;
  endclass

  class uvm_config_db #(type T = int);
    static function void set(uvm_component cntxt, string inst_name,
                             string field_name, T value);
    endfunction
    static function bit get(uvm_component cntxt, string inst_name,
                            string field_name, inout T value);
      return 1'b0;
    endfunction
  endclass
endpackage
)sv";

/// 用 slang 的**函式庫預設選項**編譯樁 + 使用者程式碼。
///
/// 刻意不開 LintMode（見 docs/design/01-config-db-check.md §3.1）：
/// 開了會讓 generic 特化被導進私有 map，靜默切斷取 T 的路徑。
/// lintMode=true 時開啟 CompilationFlags::LintMode。**產品程式碼不該這樣做**
/// （見 docs/design/01-config-db-check.md §3.1），這個開關只給「記錄 LintMode
/// 下實際行為」的測試使用。
inline std::unique_ptr<slang::ast::Compilation> compileWithStub(std::string_view userCode,
                                                                bool lintMode = false) {
    slang::Bag options;
    if (lintMode) {
        slang::ast::CompilationOptions compilationOptions;
        compilationOptions.flags |= slang::ast::CompilationFlags::LintMode;
        options.set(compilationOptions);
    }
    auto compilation = std::make_unique<slang::ast::Compilation>(options);
    compilation->addSyntaxTree(slang::syntax::SyntaxTree::fromText(ConfigDbStub, std::string_view("uvm_stub.sv")));
    compilation->addSyntaxTree(slang::syntax::SyntaxTree::fromText(userCode, std::string_view("user.sv")));
    return compilation;
}

/// 把樁與使用者程式碼**都**指派給一個 SourceLibrary，用來測「衝突兩端都在
/// 函式庫裡」的情形。
///
/// 需要這個而不能只靠真實 UVM 的整合測試：UVM 內部本來就沒有型別衝突，
/// 那條整合測試無論有沒有排除邏輯都會通過（空洞測試）。這裡可以精確構造。
struct LibraryCompilation {
    slang::SourceManager sourceManager;
    slang::SourceLibrary library{"testlib", 0};
    std::unique_ptr<slang::ast::Compilation> compilation;

    explicit LibraryCompilation(std::string_view userCode) {
        compilation = std::make_unique<slang::ast::Compilation>();
        auto stubBuffer = sourceManager.assignText("uvm_stub.sv", ConfigDbStub,
                                                   slang::SourceLocation(), &library);
        auto userBuffer = sourceManager.assignText("lib_code.sv", userCode,
                                                   slang::SourceLocation(), &library);
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(stubBuffer, sourceManager));
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(userBuffer, sourceManager));
    }
};

/// 函式庫程式碼與使用者程式碼並存：第一段（連同樁）指派給 SourceLibrary，
/// 第二段不指派。用來測「衝突橫跨兩種來源」的各種組合。
///
/// 函式庫那份先加入，因此走訪時會先出現 —— 這正是「以先出現者當代表」會出錯
/// 的情境，測試需要重現它。
struct MixedCompilation {
    slang::SourceManager sourceManager;
    slang::SourceLibrary library{"testlib", 0};
    std::unique_ptr<slang::ast::Compilation> compilation;

    MixedCompilation(std::string_view libraryCode, std::string_view userCode) {
        compilation = std::make_unique<slang::ast::Compilation>();
        auto stubBuffer = sourceManager.assignText("uvm_stub.sv", ConfigDbStub,
                                                   slang::SourceLocation(), &library);
        auto libraryBuffer = sourceManager.assignText("lib_code.sv", libraryCode,
                                                      slang::SourceLocation(), &library);
        auto userBuffer = sourceManager.assignText("user_code.sv", userCode);
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(stubBuffer, sourceManager));
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(libraryBuffer, sourceManager));
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(userBuffer, sourceManager));
    }

    /// 這個位置是否落在使用者的程式碼裡。
    bool isUserLocation(slang::SourceLocation location) const {
        return sourceManager.getLibraryFor(location.buffer()) == nullptr;
    }
};

/// 把**真實 UVM**（third_party/uvm，由 CMake 以 DARKFIELD_UVM_SRC_DIR 傳入）
/// 與一段使用者程式碼一起編譯。
///
/// UVM 被指派到一個具名的 SourceLibrary，因此 collector 會透過
/// SourceManager::getLibraryFor() 把 UVM 內部的呼叫判定為 SourceOrigin::Library。
/// 使用者程式碼不指派 library，維持 SourceOrigin::User。
///
/// 使用者這一段可以是**內嵌文字**，也可以是 tests/fixtures 底下的**檔案**
/// （用 FromFile 標記選擇後者）。fixture 檔存在的意義就是能被真的跑過 ——
/// 只寫在 README 裡的手動重現步驟不算測試。
struct RealUvmCompilation {
    slang::SourceManager sourceManager;
    slang::SourceLibrary uvmLibrary{"uvm", 0};
    slang::Bag options;
    std::unique_ptr<slang::ast::Compilation> compilation;

    /// 標記型別：選擇「第二個引數是檔案路徑」那個建構子。
    struct FromFile {};

    explicit RealUvmCompilation(std::string_view userCode) {
        addUvm();
        addUser(sourceManager.assignText("user.sv", userCode));
    }

    RealUvmCompilation(FromFile, const std::filesystem::path& userFile) {
        addUvm();
        auto buffer = sourceManager.readSource(userFile, nullptr);
        if (!buffer)
            throw std::runtime_error("讀不到 fixture 檔：" + userFile.string());
        addUser(*buffer);
    }

    /// 這個位置是否落在使用者的程式碼裡（而非 UVM 函式庫）。
    bool isUserLocation(slang::SourceLocation location) const {
        return sourceManager.getLibraryFor(location.buffer()) == nullptr;
    }

private:
    void addUvm() {
        slang::parsing::PreprocessorOptions ppOptions;
        ppOptions.additionalIncludePaths.push_back(std::filesystem::path(DARKFIELD_UVM_SRC_DIR));
        options.set(ppOptions);

        compilation = std::make_unique<slang::ast::Compilation>(options);

        auto uvmBuffer = sourceManager.readSource(
            std::filesystem::path(DARKFIELD_UVM_SRC_DIR) / "uvm_pkg.sv", &uvmLibrary);
        if (!uvmBuffer)
            throw std::runtime_error("讀不到真實 UVM 的 uvm_pkg.sv");
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(*uvmBuffer, sourceManager, options));
    }

    void addUser(slang::SourceBuffer buffer) {
        compilation->addSyntaxTree(
            slang::syntax::SyntaxTree::fromBuffer(buffer, sourceManager, options));
    }
};

/// tests/fixtures 的根目錄，由 CMake 以 DARKFIELD_FIXTURE_DIR 傳入。
inline std::filesystem::path fixtureDir() {
    return std::filesystem::path(DARKFIELD_FIXTURE_DIR);
}

} // namespace darkfield::test
