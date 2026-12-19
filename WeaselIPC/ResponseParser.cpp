#include "stdafx.h"
#include <StringAlgorithm.hpp>
#include <WeaselIPC.h>
#include "Deserializer.h"

using namespace weasel;

ResponseParser::ResponseParser(std::wstring* commit,
                               Context* context,
                               Status* status,
                               Config* config,
                               UIStyle* style)
    : p_commit(commit),
      p_context(context),
      p_status(status),
      p_config(config),
      p_style(style) {
  Deserializer::Initialize(this);
}

bool ResponseParser::operator()(LPWSTR buffer, UINT length) {
  // Parse into a private snapshot. A malformed/truncated archive must not
  // partially overwrite live style, candidates, status or committed text.
  std::wstring commit = p_commit ? *p_commit : std::wstring();
  Context context = p_context ? *p_context : Context();
  Status status = p_status ? *p_status : Status();
  Config config = p_config ? *p_config : Config();
  UIStyle style = p_style ? *p_style : UIStyle();
  ResponseParser staged(
      p_commit ? &commit : nullptr, p_context ? &context : nullptr,
      p_status ? &status : nullptr, p_config ? &config : nullptr,
      p_style ? &style : nullptr);
  if (!staged.Parse(buffer, length))
    return false;
  if (p_commit)
    *p_commit = std::move(commit);
  if (p_context)
    *p_context = std::move(context);
  if (p_status)
    *p_status = std::move(status);
  if (p_config)
    *p_config = std::move(config);
  if (p_style)
    *p_style = std::move(style);
  return true;
}

bool ResponseParser::Parse(LPWSTR buffer, UINT length) {
  wbufferstream bs(buffer, length);
  std::wstring line;
  while (bs.good()) {
    std::getline(bs, line);
    if (!bs.good())
      return false;

    // file ends
    if (line == L".")
      return true;

    Feed(line);
    if (failed_)
      return false;
  }
  return false;
}

void ResponseParser::Feed(const std::wstring& line) {
  // ignore blank lines and comments
  if (line.empty() || line.find_first_of(L'#') == 0)
    return;

  Deserializer::KeyType key;
  std::wstring value;

  // extract key (split by L'.') and value
  std::wstring::size_type sep_pos = line.find_first_of(L'=');
  if (sep_pos == std::wstring::npos)
    return;
  split(key, line.substr(0, sep_pos), L".");
  if (key.empty())
    return;
  value = line.substr(sep_pos + 1);

  // first part of the key serve as action type
  std::wstring const& action = key[0];

  // get required action deserializer instance
  std::map<std::wstring, Deserializer::Ptr>::iterator i =
      deserializers.find(action);
  if (i == deserializers.end()) {
    // line ignored... since corresponding deserializer is not active
    return;
  }

  // dispatch
  Deserializer::Ptr p = i->second;
  p->Store(key, value);
}
