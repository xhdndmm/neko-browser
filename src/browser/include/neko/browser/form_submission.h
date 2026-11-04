#pragma once

#include "neko/dom/element.h"

#include <optional>
#include <string>

namespace neko::browser {

// A login captured from a form submission, offered to the user for saving.
// Carries the plaintext password only for the moment between the submit and
// the user's decision; it never enters a TabSnapshot.
struct PendingCredential
{
  std::string origin;
  std::string username;
  std::string password;
};

// One submission's computed navigation (WHATWG HTML §4.10.22.3): the resolved
// action URL, method, encoded entry list and target keyword.  Assembled under
// the page's DOM lock and applied after it is released, or captured at the
// form.submit() call and applied when the queued navigation drains (see
// page_scripts.h ScriptRequestedFormSubmission).
//
// Lives outside BrowserController so page_scripts.h can embed it without a
// dependency on the controller header.
struct PreparedFormSubmission
{
  std::string url;
  std::string method;
  std::string body;
  std::string content_type;
  // Effective target keyword; "_blank" opens a new tab.
  std::string target;
  std::optional<PendingCredential> credential;
};

// Computes the effective action/method/enctype/target and the encoded entry
// list of |form| (HTML §4.10.22.3 "mutate action URL" and "submit a form to
// the form's target").  Caller holds the form document's DOM lock; all state
// is read from the live elements, so the result is only correct while that
// lock is held.  |document_url| is the form document's URL; |submitter| may
// be null (submit()).  Returns false when the form cannot be submitted.
bool PrepareFormSubmissionData(const std::string& document_url,
                               const dom::Element& form,
                               const dom::Element* submitter,
                               PreparedFormSubmission* out);

} // namespace neko::browser
