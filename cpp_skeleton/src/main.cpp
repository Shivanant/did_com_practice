#include <cstring>
#include <iostream>

#include "local_mediator_demo.h"
#include "two_agent_goal_demo.h"

// Usage:
//   agent_ffi_starter                  -> runs hosted-mediator demo (default)
//   agent_ffi_starter local            -> runs local-mediator demo
//                                         (reads MEDIATOR_ENDPOINT, default
//                                          http://localhost:3000)
//   agent_ffi_starter hosted           -> explicit hosted-mediator demo
int main(int argc, char** argv) {
  const char* mode = (argc > 1) ? argv[1] : "hosted";

  if (std::strcmp(mode, "local") == 0) {
    return RunLocalMediatorDemo();
  }
  if (std::strcmp(mode, "hosted") == 0) {
    return RunTwoAgentGoalDemo();
  }

  std::cerr << "Unknown mode: " << mode
            << " (expected 'local' or 'hosted')\n";
  return 2;
}
