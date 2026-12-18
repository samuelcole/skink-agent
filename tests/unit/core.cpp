#include "providers/chat_payload.h"
#include "storage/store.h"
#include <stdexcept>

int main() {
  ChatStore store;
  auto key = store.create("native", "/one");
  if (key != "native-1" || !store.turns(key, "/one").empty() ||
      !store.list({}, {}).empty())
    throw std::runtime_error("new chats must stay out of history");
  bool rejected = false;
  try {
    store.turns(key, "/two");
  } catch (const std::runtime_error &) {
    rejected = true;
  }
  if (!rejected)
    throw std::runtime_error("cross-directory replay");

  std::vector<common_chat_msg> history(2);
  history[0].role = "assistant";
  history[0].tool_calls.emplace_back();
  auto &call = history[0].tool_calls.front();
  call.id = "call-1";
  call.name = "read";
  call.arguments = "{}";
  history[1].role = "tool";
  history[1].tool_call_id = call.id;
  history[1].content = "result";
  ChatPayload payload({key, history, {}, {}});
  if (payload.messages.at(0).at("tool_calls").at(0).at("id") != call.id ||
      payload.messages.at(1).at("tool_call_id") != call.id)
    throw std::runtime_error("tool result lost its call ID");
}
