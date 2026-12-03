#include <huxerui/huxerui.h>
#include <huxerui/print.h>

#include <charconv>
#include <exception>
#include <utility>

using namespace huxerui;
using namespace huxerui::print;

namespace {

std::string Describe(const PrintResult<Submission>& result) {
  if (!result.Succeeded()) {
    return result.Error().message;
  }
  switch (result.Value().outcome) {
    case SubmissionOutcome::Accepted: return "Print submission accepted.";
    case SubmissionOutcome::Cancelled: return "Printing was cancelled.";
    case SubmissionOutcome::FlowOpened: return "The browser opened its print flow.";
    case SubmissionOutcome::Unknown: return "The system did not report a submission result.";
  }
  return {};
}

std::optional<std::size_t> ParsePage(std::string_view value) {
  std::size_t page = 0;
  const auto end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, page);
  if (parsed.ec != std::errc{} || parsed.ptr != end || page == 0) {
    return {};
  }
  return page;
}

struct PrintDestinations {
  std::vector<std::optional<Printer>> options{std::nullopt};
  std::size_t selected_index = 0;
};

[[huxerui::composable]] View PrintPreview() {
  const auto picker = UseService<FilePicker>();
  const auto printing = UseService<PrintService>();
  const auto owner = UseWindow();
  const auto tasks = UseTaskScope();
  const auto selected = UseState(std::shared_ptr<const FileReference>{});
  const auto first = UseState(TextEditingValue::FromText("2"));
  const auto last = UseState(TextEditingValue::FromText("4"));
  const auto busy = UseState(false);
  const auto status = UseState(std::string{});
  const auto capabilities = UseState(PrintCapabilities{});
  const auto destinations = UseState(PrintDestinations{});

  Lifecycle([=] {
    tasks.Launch([=]() -> Task<void> {
      try {
        auto result = co_await printing->QueryCapabilitiesAsync();
        if (result.Succeeded()) {
          capabilities = result.Value();
        } else {
          status = result.Error().message;
        }
      } catch (const std::exception& error) {
        status = std::string(error.what());
      }
    });
  });

  const auto file = static_cast<std::shared_ptr<const FileReference>>(selected);
  const bool can_pick_printer = capabilities->can_pick_printer;
  const bool can_choose_printer = capabilities->can_submit_directly &&
      (can_pick_printer || capabilities->can_enumerate_printers);
  const bool can_print = !busy && file &&
      (destinations->options[destinations->selected_index] || capabilities->can_show_dialog);
  const auto choose_printer = [=] {
    busy = true;
    tasks.Launch([=]() -> Task<void> {
      try {
        if (can_pick_printer) {
          auto result = co_await printing->PickPrinterAsync(owner);
          if (!result.Succeeded()) {
            status = result.Error().message;
          } else if (result.Value()) {
            destinations = PrintDestinations{{std::nullopt, std::move(result).Value()}, 1};
            status = std::string{};
          }
        } else {
          auto result = co_await printing->EnumeratePrintersAsync();
          if (!result.Succeeded()) {
            status = result.Error().message;
          } else {
            PrintDestinations found;
            for (auto& printer : result.Value()) {
              found.options.emplace_back(std::move(printer));
            }
            status = found.options.size() == 1 ? std::string{"No printers found."} : std::string{};
            destinations = std::move(found);
          }
        }
      } catch (const std::exception& error) {
        status = std::string(error.what());
      }
      busy = false;
    });
  };
  const auto print = [=](PrintOptions options) {
    const auto printer = destinations->options[destinations->selected_index];
    busy = true;
    tasks.Launch([=, options = std::move(options)]() mutable -> Task<void> {
      try {
        if (printer) {
          status = Describe(co_await printing->SubmitAsync(*printer, *file, std::move(options)));
        } else {
          status = Describe(co_await printing->ShowDialogAsync(owner, *file, std::move(options)));
        }
      } catch (const std::exception& error) {
        status = std::string(error.what());
      }
      busy = false;
    });
  };

  return ScrollView {
    Column {
      Text("Print", TextRole::Title),
      Button("Choose PDF or image").With(Enabled(!busy && picker->CanOpenFiles())).OnClick([=] {
        busy = true;
        tasks.Launch([=]() -> Task<void> {
          try {
            FilePickerFilter filter{
                .name = "Printable files",
                .extensions = {"pdf", "png", "jpg", "jpeg"},
                .content_types = {"application/pdf", "image/png", "image/jpeg"},
            };
            if (auto picked = co_await picker->OpenFileAsync(std::move(filter))) {
              selected = std::make_shared<const FileReference>(std::move(*picked));
              status = std::string{};
            }
          } catch (const std::exception& error) {
            status = std::string(error.what());
          }
          busy = false;
        });
      }),
      Text(file ? file->Name() : "No file selected"),
      can_choose_printer ? View(Button(can_pick_printer ? "Choose printer" : "Find printers")
          .With(Enabled(!busy)).OnClick(choose_printer)) : View{},
      destinations->options.size() > 1
          ? View(Select(destinations->options, destinations->selected_index, [](const std::optional<Printer>& printer) {
              if (!printer) {
                return Text("System print dialog");
              }
              const auto name = printer->Name();
              return Text(name.empty() ? "Unnamed printer" : name);
            }).Label("Printer").With(Enabled(!busy)).OnChanged([destinations](std::size_t index) {
              destinations.Update([index](PrintDestinations& value) { value.selected_index = index; });
            }))
          : View{},
      TextField(first).Label("First page").OnChanged([first](const TextEditingValue& value) { first = value; }),
      TextField(last).Label("Last page").OnChanged([last](const TextEditingValue& value) { last = value; }),
      Flow {
        Button("Print selected pages").With(Enabled(can_print)).OnClick([=] {
          const auto start = ParsePage(first->text);
          const auto end = ParsePage(last->text);
          if (!start || !end || *start > *end) {
            status = std::string{"Enter a valid first and last page."};
            return;
          }
          print({.pages = {{*start, *end}}});
        }),
        Button("Print whole file").With(Enabled(can_print)).OnClick([print] { print({}); }),
      }.With(Spacing(8)),
      status->empty() ? View{} : View(Text(static_cast<std::string>(status))),
    }.With(Padding(20), Spacing(12), CrossAlign(CrossAxisAlignment::Stretch)),
  };
}

} // namespace

View App() {
  return MaterialTheme {PrintPreview()};
}

const Application application{
    App,
    {
        .window = {
            .title = "Print Preview",
            .initial_size = {680, 520},
        },
        .application_hooks = {huxerui::print::Install},
    }
};
