#pragma once

#include "../../../src/print_internal.h"

namespace huxerui::print::detail {

struct QueueInfo {
  std::string id;
  std::string name;
};

struct QueueSetup {
  PageGeometry geometry;
  std::vector<std::pair<std::string, std::string>> options;
};

PrintResult<std::vector<QueueInfo>> EnumerateQueues();
PrintResult<PrinterCapabilities> QueryQueue(const std::string& id);
PrintResult<QueueSetup> ConfigureQueue(const std::string& id, const PrintSettings& settings);
PrintResult<Submission> SendToQueue(std::stop_token stop, std::string id, std::string title,
                                    QueueSetup setup, Bytes pdf);

} // namespace huxerui::print::detail
