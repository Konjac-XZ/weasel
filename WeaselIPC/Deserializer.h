#pragma once
#include <ResponseParser.h>
#include <functional>

namespace weasel {

template <typename T>
bool TryDeserialize(const std::wstring& value, T& target) {
  try {
    std::wstringstream stream(value);
    boost::archive::text_wiarchive archive(stream);
    T parsed;
    archive >> parsed;
    stream >> std::ws;
    if (!stream.eof()) {
      OutputDebugStringA("Weasel IPC archive rejected: trailing data\n");
      return false;
    }
    target = std::move(parsed);
    return true;
  } catch (const boost::archive::archive_exception& e) {
    const std::string msg =
        std::string("Weasel IPC archive rejected: ") + e.what() + "\n";
    OutputDebugStringA(msg.c_str());
    return false;
  }
}
class Deserializer {
 public:
  typedef std::vector<std::wstring> KeyType;
  typedef std::shared_ptr<Deserializer> Ptr;
  typedef std::function<Ptr(ResponseParser* pTarget)> Factory;

  Deserializer(ResponseParser* pTarget) : m_pTarget(pTarget) {}
  virtual ~Deserializer() {}
  virtual void Store(KeyType const& key, std::wstring const& value) {}

  static void Initialize(ResponseParser* pTarget);
  static void Define(std::wstring const& action, Factory factory);
  static bool Require(std::wstring const& action, ResponseParser* pTarget);

 protected:
  ResponseParser* m_pTarget;

 private:
  static std::map<std::wstring, Factory> s_factories;
};

}  // namespace weasel
