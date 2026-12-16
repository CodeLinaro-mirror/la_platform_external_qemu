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

#pragma once

#include <cstddef>
#include <string>
#include <unordered_set>

#include "client/crash_report_database.h"
#include "client/prune_crash_reports.h"

namespace android {
namespace crashreport {

inline constexpr int kMaxCrashReportAgeDays = 7;
inline constexpr size_t kMaxCrashDatabaseSizeMiB = 64;

// Wraps Crashpad's size-or-age BinaryPruneCondition while exempting
// |protected_uuids| (such as in-flight uploads) without counting protected
// reports toward the size budget. |protected_uuids| must outlive this
// condition.
//
// Relies on crashpad::PruneCrashReportDatabase sorting candidate reports by
// creation_time descending (client/prune_crash_reports.cc) so stateful
// DatabaseSizePruneCondition keeps the newest reports up to |max_size_kb| and
// prunes older ones. DatabaseSizePruneCondition sits on the LHS of
// BinaryPruneCondition::OR (matching PruneCondition::GetDefault()) so its
// running byte total is updated before short-circuiting on age.
class RetainedReportsPruneCondition final : public crashpad::PruneCondition {
public:
    RetainedReportsPruneCondition(
            int max_age_days,
            size_t max_size_kb,
            const std::unordered_set<std::string>& protected_uuids);
    RetainedReportsPruneCondition(int,
                                  size_t,
                                  const std::unordered_set<std::string>&&) =
            delete;

    RetainedReportsPruneCondition(const RetainedReportsPruneCondition&) =
            delete;
    RetainedReportsPruneCondition& operator=(
            const RetainedReportsPruneCondition&) = delete;

    bool ShouldPruneReport(
            const crashpad::CrashReportDatabase::Report& report) override;

private:
    crashpad::BinaryPruneCondition mSizeOrAgeCondition;
    const std::unordered_set<std::string>& mProtectedUuids;
};

// Prunes local crash reports from |db| that exceed |max_age_days| or cause the
// database to exceed |max_size_kb|, exempting any report whose UUID string is
// present in |protected_uuids|. Returns the number of deleted reports, or 0 if
// |db| is null.
size_t PruneDatabaseWithProtectedUuids(
        crashpad::CrashReportDatabase* db,
        int max_age_days,
        size_t max_size_kb,
        const std::unordered_set<std::string>& protected_uuids);

}  // namespace crashreport
}  // namespace android
