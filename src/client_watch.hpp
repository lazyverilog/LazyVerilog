#pragma once

#include <functional>

/// Ends this process when its client has gone and the end of the input does not
/// tell so.
///
/// A client that dies closes its end of the pipes, and the server reads the end
/// of its input.  Not when another process holds a copy of that end: the input
/// never ends, or a reply waits for ever in a full pipe nobody reads.  LSP gives
/// `initialize` the client's process id for this.
///
/// Watches @p client_pid, if this process descends from it: started by it, or by
/// a wrapper.  From a container or another host the id names nothing here, or a
/// stranger whose end means nothing.  When the client has gone @p on_gone is
/// called, on a thread of its own, to finish as at the end of the input; half a
/// minute later the process ends, whatever is still waiting.  A client that has
/// died before this call is not seen.
///
/// Does nothing on Windows.
void watch_client(int client_pid, std::function<void()> on_gone);
