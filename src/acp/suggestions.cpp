#include "agent/check.h"
#include "agent/session.h"
#include <cstddef>
#include <exception>
using namespace std;
using json = nlohmann::json;

namespace {
// How many suggestions the list shows at once.
constexpr size_t SUGGESTION_LIMIT = 3;
} // namespace

// Only an ACP client reaches this. Nothing here adds a suggestion: only the
// agent proposes one, so no page tool and no model output can plant one.
void Session::suggestionRequest(const json &id, const json &p) {
  try {
    if (!p.contains("action")) {
      require(p.empty());
      try {
        seedFirstDaySuggestions();
      } catch (const exception &) {
        // A store that can't be written yet still lists; the seeds are
        // offered on the next list.
      }
      result(id, {{"suggestions", suggestions.list(SUGGESTION_LIMIT)}});
      return;
    }
    const auto &action = p.at("action");
    require(p.size() == 2);
    auto target = p.at("id").get<string>();
    if (action == "accept") {
      // The suggestion stays listed until its item is on the list, so a
      // failure loses nothing. If it can't then be taken off, the item goes
      // again, or another try would add a second one.
      auto fields = suggestions.fields(target);
      auto item = items.add(fields);
      try {
        suggestions.remove(target);
      } catch (...) {
        items.remove(item.at("identifier"));
        throw;
      }
      describeItem(item);
      result(id, {{"item", std::move(item)}});
      return;
    }
    require(action == "dismiss");
    suggestions.dismiss(target);
    result(id);
  } catch (const NoSpace &) {
    errorReply(id, -32603, {{"reason", "no_space"}});
  } catch (const SuggestionsUnreadable &) {
    errorReply(id, -32603, {{"reason", "suggestions_unreadable"}});
  } catch (const ItemsUnreadable &) {
    errorReply(id, -32603, {{"reason", "items_unreadable"}});
  }
}

// The first-day suggestions, offered once on a store nothing has been written
// to: never on a store whose item list has ever been written. One locked
// write, in reverse order, so the newest-first list reads recipe, news,
// book.
void Session::seedFirstDaySuggestions() {
  if (items.everUsed())
    return;
  suggestions.seed("first_day",
                   {
                       {"book", "Find a well-reviewed book to read this weekend."},
                       {"news", "Open today's top news story and sum it up in three lines."},
                       {"recipe", "Find a simple weeknight pasta recipe and open it."},
                   });
}
