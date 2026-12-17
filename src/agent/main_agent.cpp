#include <unistd.h>

#include "agent/agent_server.h"

int main() { return agent::run_agent_loop(STDIN_FILENO, STDOUT_FILENO); }
