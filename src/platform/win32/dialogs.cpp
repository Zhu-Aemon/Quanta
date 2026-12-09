#include "platform/win32/dialogs.h"

#include <shobjidl.h>

#include <cstdio>
#include <filesystem>
#include <string>

#include "core/file.h"

namespace platform {
namespace {

std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
  return out;
}

std::wstring to_wide(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  std::wstring out(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

std::string shell_item_path(IShellItem* item) {
  if (!item) return {};
  PWSTR raw = nullptr;
  std::string out;
  if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw))) {
    out = to_utf8(raw);
    ::CoTaskMemFree(raw);
  }
  return out;
}

}  // namespace

std::string pick_folder_dialog(HWND owner, const std::string& start) {
  const HRESULT init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool uninit = SUCCEEDED(init);
  std::string result;
  IFileOpenDialog* dialog = nullptr;
  const HRESULT created = ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(&dialog));
  if (SUCCEEDED(created)) {
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dialog->SetTitle(L"打开文件夹");
    if (!start.empty()) {
      IShellItem* folder = nullptr;
      const std::wstring dir = to_wide(start);
      if (SUCCEEDED(::SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
        dialog->SetFolder(folder);
        folder->Release();
      }
    }
    const HRESULT shown = dialog->Show(owner);
    if (SUCCEEDED(shown)) {
      IShellItem* item = nullptr;
      if (SUCCEEDED(dialog->GetResult(&item))) {
        result = shell_item_path(item);
        item->Release();
      }
    } else if (shown != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
      std::fprintf(stderr, "pick_folder_dialog: Show 失败 0x%08lX\n",
                   static_cast<unsigned long>(shown));
    }
    dialog->Release();
  } else {
    std::fprintf(stderr, "pick_folder_dialog: CoCreateInstance 失败 0x%08lX（CoInitialize 0x%08lX）\n",
                 static_cast<unsigned long>(created), static_cast<unsigned long>(init));
  }
  if (uninit) ::CoUninitialize();
  return result;
}

std::string pick_file_dialog(HWND owner, bool save, const std::string& suggested) {
  const HRESULT init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool uninit = SUCCEEDED(init);
  std::string result;
  const std::filesystem::path suggested_path = core::to_path(suggested);

  if (save) {
    IFileSaveDialog* dialog = nullptr;
    const HRESULT created = ::CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                               IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(created)) {
      DWORD options = 0;
      dialog->GetOptions(&options);
      dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST);
      dialog->SetTitle(L"另存为");
      if (!suggested_path.filename().empty())
        dialog->SetFileName(to_wide(core::from_path(suggested_path.filename())).c_str());
      if (!suggested_path.parent_path().empty()) {
        IShellItem* folder = nullptr;
        const std::wstring dir = suggested_path.parent_path().wstring();
        if (SUCCEEDED(::SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
          dialog->SetFolder(folder);
          folder->Release();
        }
      }
      const HRESULT shown = dialog->Show(owner);
      if (SUCCEEDED(shown)) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
          result = shell_item_path(item);
          item->Release();
        }
      } else if (shown != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        std::fprintf(stderr, "pick_file_dialog(save): Show 失败 0x%08lX\n",
                     static_cast<unsigned long>(shown));
      }
      dialog->Release();
    } else {
      std::fprintf(stderr,
                   "pick_file_dialog(save): CoCreateInstance 失败 0x%08lX（CoInitialize 0x%08lX）\n",
                   static_cast<unsigned long>(created), static_cast<unsigned long>(init));
    }
  } else {
    IFileOpenDialog* dialog = nullptr;
    const HRESULT created = ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                               IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(created)) {
      DWORD options = 0;
      dialog->GetOptions(&options);
      dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
      dialog->SetTitle(L"打开文件");
      if (!suggested_path.empty()) {
        std::error_code ec;
        const std::filesystem::path folder = std::filesystem::is_directory(suggested_path, ec)
                                                 ? suggested_path
                                                 : suggested_path.parent_path();
        IShellItem* initial = nullptr;
        if (!folder.empty() &&
            SUCCEEDED(::SHCreateItemFromParsingName(folder.wstring().c_str(), nullptr,
                                                    IID_PPV_ARGS(&initial)))) {
          dialog->SetFolder(initial);
          initial->Release();
        }
      }
      const HRESULT shown = dialog->Show(owner);
      if (SUCCEEDED(shown)) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
          result = shell_item_path(item);
          item->Release();
        }
      } else if (shown != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        std::fprintf(stderr, "pick_file_dialog: Show 失败 0x%08lX\n",
                     static_cast<unsigned long>(shown));
      }
      dialog->Release();
    } else {
      std::fprintf(stderr, "pick_file_dialog: CoCreateInstance 失败 0x%08lX（CoInitialize 0x%08lX）\n",
                   static_cast<unsigned long>(created), static_cast<unsigned long>(init));
    }
  }

  if (uninit) ::CoUninitialize();
  return result;
}

}  // namespace platform
