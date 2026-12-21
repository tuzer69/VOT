// Отбор исходных видео через план партии, без обработки звука.
#include "support.hpp"

using namespace vot;
using namespace vot::testing;

namespace {

// Останавливаем партию в момент выдачи плана, до запуска рабочих потоков.
struct PlanOnly : Recorder {
  jobs::Batch batch;

  PlanOnly(const Layout& layout, const jobs::BatchRequest& request) : batch(layout, request, *this) {}

  void planned(const jobs::Plan& p) override {
    Recorder::planned(p);
    batch.stop();
  }

  void run() {
    batch.start();
    batch.wait();
  }
};

TEST(source_videos_exclude_application_and_output_folders_before_taking_the_first_paths) {
  Fixture f;
  const fs::path lessons = f.root / "lessons";
  fs::create_directories(lessons);
  for (const char* name : {"z.mp4", "b.mp4", "a.mp4", "0.txt"}) write_text_new(lessons / name, "");

  // Первая партия оставляет настоящий отчёт о прежней папке результата.
  jobs::BatchRequest request;
  request.input = lessons;
  request.output = f.root / "archive";
  PlanOnly previous(f.layout, request);
  previous.run();
  CHECK(previous.summary.planned);
  CHECK(fs::exists(previous.summary.report));

  // Каждая из этих папок попала бы в начало списка при сортировке по пути.
  for (const char* name : {"VOT", "app", "archive", "current"}) {
    fs::create_directories(f.root / name);
    write_text_new(f.root / name / "copy.mp4", "");
  }
  request.input = f.root;
  request.output = f.root / "current";
  request.limit = 2;
  PlanOnly current(f.layout, request);
  current.run();
  CHECK_EQ(current.summary.error, "");
  CHECK_EQ(current.plan.files.size(), 2u);
  CHECK_EQ(current.plan.files[0], to_utf8(fs::path("lessons") / "a.mp4"));
  CHECK_EQ(current.plan.files[1], to_utf8(fs::path("lessons") / "b.mp4"));
}

TEST(source_videos_keep_an_explicit_file_even_when_its_extension_is_not_in_the_folder_filter) {
  Fixture f;
  jobs::BatchRequest request;
  request.input = f.root / "lesson.data";
  write_text_new(request.input, "");
  write_text_new(f.root / "another.mp4", "");

  PlanOnly selected(f.layout, request);
  selected.run();
  CHECK_EQ(selected.summary.error, "");
  CHECK_EQ(selected.plan.root, f.root);
  CHECK_EQ(selected.plan.files.size(), 1u);
  CHECK_EQ(selected.plan.files.front(), "lesson.data");
}

TEST(source_videos_cancelled_before_folder_scan_leave_no_plan_or_output) {
  Fixture f;
  jobs::BatchRequest request;
  request.input = f.root;
  request.output = f.root / "out";
  write_text_new(f.root / "lesson.mp4", "");

  Recorder observer;
  jobs::Batch batch(f.layout, request, observer);
  batch.stop();
  batch.start();
  batch.wait();

  CHECK(observer.summary.stopped);
  CHECK_EQ(observer.summary.error, "");
  CHECK(!observer.summary.planned);
  CHECK(observer.plan.files.empty());
  CHECK(observer.summary.report.empty());
  CHECK(!fs::exists(*request.output));
}

TEST(source_videos_report_busy_output_before_an_empty_folder) {
  Fixture f;
  jobs::BatchRequest request;
  request.input = f.root / "empty";
  request.output = f.root / "out";
  fs::create_directories(request.input);
  fs::create_directories(*request.output);
  const auto held = platform::lock_output(results::folder_key(*request.output));
  CHECK(held != nullptr);

  PlanOnly attempt(f.layout, request);
  attempt.run();
  CHECK_EQ(attempt.summary.error, "Эта папка уже обрабатывается.");
  CHECK(!attempt.summary.planned);
  CHECK(attempt.summary.report.empty());
}

}  // namespace
