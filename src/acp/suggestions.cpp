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
      json rows = json::array();
      try {
        items.locked([&] {
          seedFirstDaySuggestions();
          rows = suggestions.list(SUGGESTION_LIMIT, items.identifiersLocked());
        });
      } catch (const ItemsUnreadable &) {
        throw;
      } catch (const exception &) {
        // An unused, read-only directory can't even create the lock file.
        // Keep offering nothing until the first seeds can be written.
        if (items.everUsed() || suggestions.everUsed() || items.removalPending())
          throw;
      }
      result(id, {{"suggestions", std::move(rows)}});
      return;
    }
    const auto &action = p.at("action");
    require(p.size() == 2);
    auto target = p.at("id").get<string>();
    require(action == "accept" || action == "dismiss");
    json item;
    items.locked([&] {
      auto fields = suggestions.fields(target);
      if (items.identifiersLocked().contains(target)) {
        suggestions.pick(target);
        // A successful accept tells the window to run the item. Never
        // return that twice, even if the first pick didn't reach disk.
        throw runtime_error("No such suggestion");
      }
      if (action == "dismiss") {
        suggestions.dismiss(target);
        return;
      }
      item = items.addLocked(fields, target);
      suggestions.pick(target);
    });
    if (action == "dismiss") {
      result(id);
      return;
    }
    describeItem(item);
    result(id, {{"item", std::move(item)}});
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
