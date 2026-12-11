#include "lmflow/flow.h"

int main() {
  if (lmflow_abi_version() != LMFLOW_ABI_VERSION) return 1;
  LMFlowGraph* graph = lmflow_graph_new();
  if (!graph) return 2;
  lmflow_graph_free(graph);
  return 0;
}
