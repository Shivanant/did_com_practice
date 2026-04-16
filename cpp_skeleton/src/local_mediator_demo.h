#pragma once

// Two-agent goal demo that connects to the LOCAL mediator server running at
// MEDIATOR_ENDPOINT (default http://localhost:3000).
//
// Fetches the OOB invitation URL from GET /invite at runtime instead of using
// a hardcoded hosted-mediator invitation.
int RunLocalMediatorDemo();
