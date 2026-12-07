// laf-dlgs
// This file is released under the terms of the MIT license.

#ifdef HAVE_CONFIG_H
  #include "config.h"
#endif

#include "dlgs/file_dialog.h"

#include "base/fs.h"
#include "os/android/android_app.h"

namespace dlgs {

class FileDialogAndroid : public FileDialog {
public:
  std::string fileName() override { return m_filename; }
  void getMultipleFileNames(base::paths& output) override
  {
    output.assign(m_filenames.begin(), m_filenames.end());
  }
  void setFileName(const std::string& filename) override { m_filename = filename; }

  Result show(void*) override
  {
    std::string name = base::get_file_name(m_filename);
    if (name.empty())
      name = "untitled";
    if (m_type == Type::SaveFile && base::get_file_extension(name).empty() &&
        !m_defExtension.empty())
      name = base::replace_extension(name, m_defExtension);

    std::string mime = "*/*";
    const std::string ext = base::get_file_extension(name);
    if (m_type == Type::SaveFile) {
      if (ext == "png")
        mime = "image/png";
      else if (ext == "gif")
        mime = "image/gif";
      else if (ext == "jpg" || ext == "jpeg")
        mime = "image/jpeg";
      else if (ext == "webp")
        mime = "image/webp";
      else
        mime = "application/octet-stream";
    }

    m_filenames.clear();
    if (!os::android_show_document_picker(int(m_type), name, mime, m_filenames))
      return Result::Error;
    if (m_filenames.empty())
      return Result::Cancel;
    m_filename = m_filenames.front();
    return Result::OK;
  }

private:
  std::string m_filename;
  std::vector<std::string> m_filenames;
};

FileDialogRef FileDialog::makeAndroid(const Spec&)
{
  return base::make_ref<FileDialogAndroid>();
}

} // namespace dlgs
