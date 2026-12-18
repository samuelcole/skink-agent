#include "providers/provider.h"
#include "codex/codex.h"
using namespace std;
unique_ptr<Provider> selectProvider(const string &source, const string &root,
                                    const atomic_bool &stop) {
  if (source == "--setup")
    return nullptr;
  if (root.empty())
    throw invalid_argument("Missing store");
  if (source == "--gateway")
    return gateway(root, stop);
  if (source == "--codex")
    return make_unique<Codex>(stop, root);
  if (source.starts_with("--"))
    throw invalid_argument("Unknown provider");
  return localProvider(source, root, stop);
}
