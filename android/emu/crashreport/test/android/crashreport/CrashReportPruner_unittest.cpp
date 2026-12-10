// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "android/crashreport/CrashReportPruner.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "aemu/base/files/PathUtils.h"
#include "android/base/testing/TestTempDir.h"
#include "base/files/file_path.h"
#include "client/crash_report_database.h"
#include "util/file/file_writer.h"
#include "util/misc/metrics.h"
#include "util/misc/uuid.h"

namespace android {
namespace crashreport {
namespace {

using crashpad::CrashReportDatabase;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

constexpr time_t kSecondsPerHour = time_t{60} * 60;
constexpr time_t kSecondsPerDay = kSecondsPerHour * 24;
constexpr uint64_t kBytesPerKiB = 1024ULL;
constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;

crashpad::UUID MakeTestUuid(uint32_t id) {
    crashpad::UUID uuid{};
    uuid.data_1 = id;
    return uuid;
}

CrashReportDatabase::Report MakeReport(uint32_t id,
                                       time_t creation_time,
                                       uint64_t total_size) {
    CrashReportDatabase::Report report;
    report.uuid = MakeTestUuid(id);
    report.creation_time = creation_time;
    report.total_size = total_size;
    return report;
}

class FakeCrashReportDatabase final : public CrashReportDatabase {
public:
    void AddPending(const Report& report) { mPending.push_back(report); }
    void AddCompleted(const Report& report) { mCompleted.push_back(report); }

    const std::vector<std::string>& deleted_uuids() const {
        return mDeletedUuids;
    }

    crashpad::Settings* GetSettings() override { return nullptr; }

    OperationStatus PrepareNewCrashReport(
            std::unique_ptr<NewReport>* /*report*/) override {
        return kDatabaseError;
    }

    OperationStatus FinishedWritingCrashReport(
            std::unique_ptr<NewReport> /*report*/,
            crashpad::UUID* /*uuid*/) override {
        return kDatabaseError;
    }

    OperationStatus LookUpCrashReport(const crashpad::UUID& /*uuid*/,
                                      Report* /*report*/) override {
        return kReportNotFound;
    }

    OperationStatus GetPendingReports(std::vector<Report>* reports) override {
        *reports = mPending;
        return kNoError;
    }

    OperationStatus GetCompletedReports(std::vector<Report>* reports) override {
        *reports = mCompleted;
        return kNoError;
    }

    OperationStatus GetReportForUploading(
            const crashpad::UUID& /*uuid*/,
            std::unique_ptr<const UploadReport>* /*report*/,
            bool /*report_metrics*/) override {
        return kReportNotFound;
    }

    OperationStatus SkipReportUpload(
            const crashpad::UUID& /*uuid*/,
            crashpad::Metrics::CrashSkippedReason /*reason*/) override {
        return kReportNotFound;
    }

    OperationStatus DeleteReport(const crashpad::UUID& uuid) override {
        mDeletedUuids.push_back(uuid.ToString());
        return kNoError;
    }

    OperationStatus RequestUpload(const crashpad::UUID& /*uuid*/) override {
        return kReportNotFound;
    }

protected:
    ::base::FilePath DatabasePath() override { return ::base::FilePath(); }

private:
    OperationStatus RecordUploadAttempt(UploadReport* /*report*/,
                                        bool /*successful*/,
                                        const std::string& /*id*/) override {
        return kDatabaseError;
    }

    std::vector<Report> mPending;
    std::vector<Report> mCompleted;
    std::vector<std::string> mDeletedUuids;
};

void WriteReportToDatabase(CrashReportDatabase* db,
                           size_t size_bytes,
                           crashpad::UUID* uuid_out) {
    *uuid_out = crashpad::UUID{};
    std::unique_ptr<CrashReportDatabase::NewReport> new_report;
    ASSERT_EQ(db->PrepareNewCrashReport(&new_report),
              CrashReportDatabase::kNoError);
    ASSERT_NE(new_report, nullptr);
    const std::string payload(size_bytes, 'x');
    ASSERT_TRUE(new_report->Writer()->Write(payload.data(), payload.size()));
    ASSERT_EQ(db->FinishedWritingCrashReport(std::move(new_report), uuid_out),
              CrashReportDatabase::kNoError);
}

TEST(CrashReportPrunerTest, DefaultRetentionLimitsMatchPolicy) {
    EXPECT_EQ(kMaxCrashReportAgeDays, 7);
    EXPECT_EQ(kMaxCrashDatabaseSizeMiB, 64U);
}

TEST(CrashReportPrunerTest, NullAndEmptyDatabasesReturnZero) {
    EXPECT_EQ(PruneDatabaseWithProtectedUuids(nullptr, kMaxCrashReportAgeDays,
                                              kMaxCrashDatabaseSizeMiB * 1024U,
                                              {}),
              0U);

    FakeCrashReportDatabase empty_db;
    EXPECT_EQ(PruneDatabaseWithProtectedUuids(&empty_db, kMaxCrashReportAgeDays,
                                              kMaxCrashDatabaseSizeMiB * 1024U,
                                              {}),
              0U);
    EXPECT_THAT(empty_db.deleted_uuids(), IsEmpty());
}

TEST(CrashReportPrunerTest, PrunesReportsOlderThanMaxAgeAcrossStates) {
    const time_t now = std::time(nullptr);
    const auto recent_pending = MakeReport(1, now, kBytesPerKiB);
    const auto six_days_completed =
            MakeReport(2, now - 6 * kSecondsPerDay, kBytesPerKiB);
    // Crashpad's AgePruneCondition truncates the cutoff down to UTC midnight;
    // keep a 1-hour margin inside 7 days and beyond 8 days so crossing UTC
    // midnight during the test cannot flip boundary assertions.
    const auto near_seven_days_pending = MakeReport(
            3, now - 7 * kSecondsPerDay + kSecondsPerHour, kBytesPerKiB);
    const auto over_eight_days_pending = MakeReport(
            4, now - 8 * kSecondsPerDay - kSecondsPerHour, kBytesPerKiB);
    const auto thirty_days_completed =
            MakeReport(5, now - 30 * kSecondsPerDay, kBytesPerKiB);

    FakeCrashReportDatabase db;
    db.AddPending(recent_pending);
    db.AddCompleted(six_days_completed);
    db.AddPending(near_seven_days_pending);
    db.AddPending(over_eight_days_pending);
    db.AddCompleted(thirty_days_completed);

    const size_t pruned = PruneDatabaseWithProtectedUuids(
            &db, kMaxCrashReportAgeDays, kMaxCrashDatabaseSizeMiB * 1024U, {});

    EXPECT_EQ(pruned, 2U);
    EXPECT_THAT(db.deleted_uuids(),
                UnorderedElementsAre(over_eight_days_pending.uuid.ToString(),
                                     thirty_days_completed.uuid.ToString()));
}

TEST(CrashReportPrunerTest, EvictsOldestReportsExceedingSizeCap) {
    const time_t now = std::time(nullptr);
    // Newest two total exactly 64 MiB (kept); older reports push past the cap.
    const auto newest_pending = MakeReport(10, now - 10, 32 * kBytesPerMiB);
    const auto middle_completed = MakeReport(11, now - 20, 32 * kBytesPerMiB);
    const auto oldest_pending = MakeReport(12, now - 30, 1);
    const auto oldest_completed = MakeReport(13, now - 40, 10 * kBytesPerMiB);

    FakeCrashReportDatabase db;
    // Insert out of chronological order to verify newest-first sorting.
    db.AddPending(oldest_pending);
    db.AddCompleted(oldest_completed);
    db.AddCompleted(middle_completed);
    db.AddPending(newest_pending);

    const size_t pruned = PruneDatabaseWithProtectedUuids(
            &db, kMaxCrashReportAgeDays, kMaxCrashDatabaseSizeMiB * 1024U, {});

    EXPECT_EQ(pruned, 2U);
    EXPECT_THAT(db.deleted_uuids(),
                UnorderedElementsAre(oldest_pending.uuid.ToString(),
                                     oldest_completed.uuid.ToString()));
}

TEST(CrashReportPrunerTest,
     ExemptsProtectedUuidsFromAgeAndSizeWithoutConsumingBudget) {
    const time_t now = std::time(nullptr);
    // Two 34 MiB protected reports (= 68 MiB > 64 MiB) plus one age-expired
    // protected report must all be spared and must not count against the
    // 64 MiB budget available to unprotected reports.
    const auto protected_inflight_1 =
            MakeReport(20, now - 10, 34 * kBytesPerMiB);
    const auto protected_inflight_2 =
            MakeReport(21, now - 20, 34 * kBytesPerMiB);
    const auto protected_expired =
            MakeReport(22, now - 14 * kSecondsPerDay, 10 * kBytesPerMiB);
    const auto unprotected_newer = MakeReport(23, now - 30, 34 * kBytesPerMiB);
    const auto unprotected_older = MakeReport(24, now - 40, 34 * kBytesPerMiB);
    const auto unprotected_expired =
            MakeReport(25, now - 9 * kSecondsPerDay, kBytesPerKiB);

    FakeCrashReportDatabase db;
    db.AddPending(protected_inflight_1);
    db.AddPending(protected_inflight_2);
    db.AddPending(protected_expired);
    db.AddCompleted(unprotected_newer);
    db.AddCompleted(unprotected_older);
    db.AddPending(unprotected_expired);

    const std::unordered_set<std::string> protected_uuids = {
            protected_inflight_1.uuid.ToString(),
            protected_inflight_2.uuid.ToString(),
            protected_expired.uuid.ToString(),
            MakeTestUuid(999).ToString(),
    };

    const size_t pruned = PruneDatabaseWithProtectedUuids(
            &db, kMaxCrashReportAgeDays, kMaxCrashDatabaseSizeMiB * 1024U,
            protected_uuids);

    EXPECT_EQ(pruned, 2U);
    EXPECT_THAT(db.deleted_uuids(),
                UnorderedElementsAre(unprotected_older.uuid.ToString(),
                                     unprotected_expired.uuid.ToString()));
}

TEST(CrashReportPrunerTest, SizeConditionUpdatesBeforeAgeShortCircuit) {
    const time_t now = std::time(nullptr);
    const std::unordered_set<std::string> no_protected;
    RetainedReportsPruneCondition condition(kMaxCrashReportAgeDays,
                                            /*max_size_kb=*/4, no_protected);

    // DatabaseSizePruneCondition must sit on the LHS of
    // BinaryPruneCondition::OR so an age-expired report still updates the
    // running size total rather than short-circuiting before size accounting
    // runs.
    const auto old_4k =
            MakeReport(30, now - 10 * kSecondsPerDay, 4 * kBytesPerKiB);
    const auto fresh_1k = MakeReport(31, now, kBytesPerKiB);

    EXPECT_TRUE(condition.ShouldPruneReport(old_4k));
    EXPECT_TRUE(condition.ShouldPruneReport(fresh_1k));
}

TEST(CrashReportPrunerTest, PrunesRealDatabaseRespectingProtectedUuids) {
    android::base::TestTempDir temp_dir("crash_report_pruner_test");
    ASSERT_NE(temp_dir.path(), nullptr);
    const std::string db_dir = temp_dir.makeSubPath("täst_中文_🚀");
    auto db = CrashReportDatabase::Initialize(::base::FilePath(
            android::base::PathUtils::asUnicodePath(db_dir.c_str()).c_str()));
    ASSERT_NE(db, nullptr);

    constexpr size_t kReportBytes = 2 * kBytesPerKiB;
    crashpad::UUID protected_pending{};
    ASSERT_NO_FATAL_FAILURE(
            WriteReportToDatabase(db.get(), kReportBytes, &protected_pending));

    crashpad::UUID protected_completed{};
    ASSERT_NO_FATAL_FAILURE(WriteReportToDatabase(db.get(), kReportBytes,
                                                  &protected_completed));
    ASSERT_EQ(db->SkipReportUpload(
                      protected_completed,
                      crashpad::Metrics::CrashSkippedReason::kUploadsDisabled),
              CrashReportDatabase::kNoError);

    crashpad::UUID older_unprotected{};
    ASSERT_NO_FATAL_FAILURE(
            WriteReportToDatabase(db.get(), kReportBytes, &older_unprotected));
    ASSERT_EQ(db->SkipReportUpload(
                      older_unprotected,
                      crashpad::Metrics::CrashSkippedReason::kUploadsDisabled),
              CrashReportDatabase::kNoError);

    CrashReportDatabase::Report older_meta;
    ASSERT_EQ(db->LookUpCrashReport(older_unprotected, &older_meta),
              CrashReportDatabase::kNoError);

    // Crashpad records creation_time with 1-second resolution; wait until the
    // clock strictly advances so newer_unprotected sorts ahead of
    // older_unprotected.
    const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::time(nullptr) <= older_meta.creation_time &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    crashpad::UUID newer_unprotected{};
    ASSERT_NO_FATAL_FAILURE(
            WriteReportToDatabase(db.get(), kReportBytes, &newer_unprotected));
    CrashReportDatabase::Report newer_meta;
    ASSERT_EQ(db->LookUpCrashReport(newer_unprotected, &newer_meta),
              CrashReportDatabase::kNoError);
    ASSERT_GT(newer_meta.creation_time, older_meta.creation_time);

    // Two protected 2 KiB reports (= 4 KiB > 3 KiB cap) must remain and must
    // not evict newer_unprotected (2 KiB <= 3 KiB), while older_unprotected
    // (2 + 2 = 4 KiB > 3 KiB) is evicted.
    const std::unordered_set<std::string> protected_uuids = {
            protected_pending.ToString(),
            protected_completed.ToString(),
    };
    const size_t pruned =
            PruneDatabaseWithProtectedUuids(db.get(), kMaxCrashReportAgeDays,
                                            /*max_size_kb=*/3, protected_uuids);

    EXPECT_EQ(pruned, 1U);

    CrashReportDatabase::Report lookup;
    EXPECT_EQ(db->LookUpCrashReport(protected_pending, &lookup),
              CrashReportDatabase::kNoError);
    EXPECT_EQ(db->LookUpCrashReport(protected_completed, &lookup),
              CrashReportDatabase::kNoError);
    EXPECT_EQ(db->LookUpCrashReport(newer_unprotected, &lookup),
              CrashReportDatabase::kNoError);
    EXPECT_EQ(db->LookUpCrashReport(older_unprotected, &lookup),
              CrashReportDatabase::kReportNotFound);

    std::vector<CrashReportDatabase::Report> pending;
    std::vector<CrashReportDatabase::Report> completed;
    ASSERT_EQ(db->GetPendingReports(&pending), CrashReportDatabase::kNoError);
    ASSERT_EQ(db->GetCompletedReports(&completed),
              CrashReportDatabase::kNoError);
    EXPECT_EQ(pending.size(), 2U);
    EXPECT_EQ(completed.size(), 1U);
}

}  // namespace
}  // namespace crashreport
}  // namespace android
