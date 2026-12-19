#include "stdafx.h"
#include "Deserializer.h"
#include "Styler.h"

using namespace weasel;

Styler::Styler(weasel::ResponseParser* pTarget) : Deserializer(pTarget) {}

Styler::~Styler() {}

void Styler::Store(weasel::Deserializer::KeyType const& key,
                   std::wstring const& value) {
  if (!m_pTarget->p_style)
    return;

  UIStyle& sty = *m_pTarget->p_style;
  if (key[0] == L"style_ext") {
    if (key.size() == 2 && key[1] == L"vertical_right_to_left")
      sty.vertical_right_to_left = value == L"1";
    if (key.size() == 2 && key[1] == L"layout_type") {
      for (int layout = 0; layout < UIStyle::LAYOUT_TYPE_LAST; ++layout) {
        if (value == std::to_wstring(layout)) {
          sty.layout_type = static_cast<UIStyle::LayoutType>(layout);
          break;
        }
      }
    }
    return;
  }
  if (!TryDeserialize(value, sty))
    m_pTarget->SetError();
}

weasel::Deserializer::Ptr Styler::Create(weasel::ResponseParser* pTarget) {
  return Deserializer::Ptr(new Styler(pTarget));
}
