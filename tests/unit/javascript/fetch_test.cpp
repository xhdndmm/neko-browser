// Public API contracts shared by Fetch and XMLHttpRequest.
#include "neko/dom/node.h"
#include "neko/javascript/dom_binding.h"

#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace neko::javascript {
namespace {

class FetchTest : public testing::Test
{
protected:
  using Headers = std::vector<std::pair<std::string, std::string>>;

  void SetUp() override
  {
    response.status = 200;
    response.body = "page data";
    PageApis apis;
    apis.location_href = [] { return "https://page.test/app/"; };
    apis.fetch = [this](const std::string&, const Headers&) {
      return base::Ok(FetchResponse(response));
    };
    apis.xhr_request =
        [this](const std::string&, const std::string&, const Headers&, const std::string&) {
          return base::Ok(FetchResponse(response));
        };
    page = std::make_unique<DomBinder>(document, apis);
  }

  // Evaluation drains QuickJS jobs. Async XHR completion needs an event-loop turn.
  void Check(const std::string& source)
  {
    auto run = page->Evaluate("globalThis.result = 'pending'; (async () => {" + source +
                              "})().then(value => globalThis.result = String(value), "
                              "error => globalThis.result = 'error: ' + error);");
    ASSERT_TRUE(run.has_value()) << run.error().message();
    (void)page->RunPendingTimers();
    auto result = page->Evaluate("globalThis.result");
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result.value().ToString().value_or("undefined"), "true") << source;
  }

  dom::Document document;
  FetchResponse response;
  std::unique_ptr<DomBinder> page;
};

TEST_F(FetchTest, XhrCompletionsRunPromiseJobsBeforeTheNextTask)
{
  const auto run = page->Evaluate(R"JS(
    const order = [];
    const timer = setTimeout(() => order.push('timer'), 0);
    const first = new XMLHttpRequest(), next = new XMLHttpRequest();
    first.open('GET', '/first');
    next.open('GET', '/second');
    first.onload = () => {
      order.push('first');
      Promise.resolve().then(() => {
        clearTimeout(timer);
        order.push('job');
      });
    };
    next.onload = () => order.push('second');
    first.send();
    next.send();
  )JS");
  ASSERT_TRUE(run.has_value()) << run.error().message();
  (void)page->RunPendingTimers();
  const auto result = page->Evaluate("order.join(',')");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().ToString().value_or(""), "first,job,second");
}

TEST_F(FetchTest, XhrReopenedDuringAnotherCompletionWaitsForItsOwnTask)
{
  const auto run = page->Evaluate(R"JS(
    const first = new XMLHttpRequest(), next = new XMLHttpRequest();
    first.open('GET', '/first');
    next.open('GET', '/old');
    first.onload = () => {
      next.open('GET', '/replacement');
      next.send();
    };
    first.send();
    next.send();
  )JS");
  ASSERT_TRUE(run.has_value()) << run.error().message();
  EXPECT_EQ(page->RunPendingTimers(), 1);
  const auto state = page->Evaluate("next.readyState === 1 && next.responseURL === ''");
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state.value().ToBoolean().value_or(false));
  EXPECT_EQ(page->RunPendingTimers(), 1);
  const auto url = page->Evaluate("next.responseURL");
  ASSERT_TRUE(url.has_value());
  EXPECT_EQ(url.value().ToString().value_or(""), "https://page.test/replacement");
}

TEST_F(FetchTest, XhrOpenResetsPreviousResponseAndDefaultsToAsync)
{
  const auto run = page->Evaluate(R"JS(
    const request = new XMLHttpRequest();
    request.open('GET', '/first', false);
    request.send();
    const first = request.responseURL;
    request.open('GET', '/next');
    request.send();
    first.endsWith('/first') && !request.responseURL && !request.status &&
      !request.responseText && request.readyState === 1;
  )JS");
  ASSERT_TRUE(run.has_value()) << run.error().message();
  EXPECT_TRUE(run.value().ToBoolean().value_or(false));
  EXPECT_EQ(page->RunPendingTimers(), 1);
}

} // namespace
} // namespace neko::javascript
