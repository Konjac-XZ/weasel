// TestResponseParser.cpp : Defines the entry point for the console application.
//

#include "stdafx.h"
#include <windows.h>
#include <ResponseParser.h>
#include <boost/archive/text_woarchive.hpp>
#include <boost/core/lightweight_test.hpp>
#include <sstream>
#include <string>
#include <vector>

namespace {

bool Parse(weasel::ResponseParser& parser, std::wstring response) {
  return parser(response.data(), static_cast<UINT>(response.size()));
}

std::wstring EncodePage(const weasel::CandidateInfo& page) {
  std::wstringstream stream;
  boost::archive::text_woarchive archive(stream);
  archive << page;
  return stream.str();
}

void TestNoop() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(Parse(parser, L"action=noop\n.\n"));
  BOOST_TEST(commit.empty());
  BOOST_TEST(ctx.empty());
}

void TestCommitPreservesContext() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  ctx.aux.str = L"從前的值";
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(Parse(parser, L"action=commit\ncommit=教這句話上屏=3.14\n.\n"));
  BOOST_TEST(commit == L"教這句話上屏=3.14");
  BOOST_TEST(ctx.preedit.empty());
  BOOST_TEST(ctx.aux.str == L"從前的值");
  BOOST_TEST(ctx.cinfo.candies.empty());
}

void TestPreeditAndAuxiliaryText() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(Parse(parser,
                   L"action=ctx\nctx.preedit=寫作串=3.14\n"
                   L"ctx.aux=sie'zuoh'chuan=3.14\n.\n"));
  BOOST_TEST(commit.empty());
  BOOST_TEST(ctx.preedit.str == L"寫作串=3.14");
  BOOST_TEST(ctx.preedit.attributes.empty());
  BOOST_TEST(ctx.aux.str == L"sie'zuoh'chuan=3.14");
}

void TestCandidateUpdatesAreAtomic() {
  weasel::CandidateInfo page;
  page.candies.emplace_back(L"候選甲");
  page.candies.emplace_back(L"候選乙");
  page.labels.emplace_back(L"1");
  page.labels.emplace_back(L"2");
  page.highlighted = 1;
  page.totalPages = 1;
  page.is_last_page = true;
  const std::wstring body = EncodePage(page);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(Parse(parser,
                   L"action=ctx\nctx.preedit=候選乙=3.14\n"
                   L"ctx.preedit.cursor=0,3,2\nctx.cand=" +
                       body + L"\n.\n"));
  BOOST_TEST(commit.empty());
  BOOST_TEST(ctx.preedit.str == L"候選乙=3.14");
  weasel::TextAttribute attr(0, 3, weasel::HIGHLIGHTED);
  attr.range.cursor = 2;
  const std::vector<weasel::TextAttribute> expected{attr};
  BOOST_TEST(ctx.preedit.attributes == expected);
  BOOST_TEST(ctx.aux.empty());
  BOOST_TEST(ctx.cinfo == page);

  // Partial candidate updates must not overwrite the page already shown.
  const weasel::Context previous = ctx;
  page.candies[0].str = L"新候選";
  page.highlighted = 0;
  const std::wstring update = EncodePage(page);
  const std::wstring next =
      L"action=ctx,commit,status\ncommit=新值\nstatus.composing=1\n"
      L"ctx.preedit=更新\nctx.cand=";
  BOOST_TEST(
      !Parse(parser, next + update.substr(0, update.size() / 2) + L"\n.\n"));
  BOOST_TEST(ctx == previous && commit.empty() && !status.composing);
  BOOST_TEST(!Parse(parser, next + update + L"\n"));
  BOOST_TEST(ctx == previous && commit.empty() && !status.composing);
  BOOST_TEST(Parse(parser, next + update + L"\n.\n"));
  BOOST_TEST(ctx.preedit.str == L"更新");
  BOOST_TEST(ctx.cinfo == page);
  BOOST_TEST(commit == L"新值" && status.composing);
}

}  // namespace

int _tmain(int argc, _TCHAR* argv[]) {
  TestNoop();
  TestCommitPreservesContext();
  TestPreeditAndAuxiliaryText();
  TestCandidateUpdatesAreAtomic();

  return boost::report_errors();
}
