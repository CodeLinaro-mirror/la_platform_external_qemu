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

#include <cstddef>
#include <string>
#include <unordered_set>

#include "client/crash_report_database.h"
#include "client/prune_crash_reports.h"

namespace android {
namespace crashreport {

RetainedReportsPruneCondition::RetainedReportsPruneCondition(
        int max_age_days,
        size_t max_size_kb,
        const std::unordered_set<std::string>& protected_uuids)
    : mSizeOrAgeCondition(crashpad::BinaryPruneCondition::OR,
                          new crashpad::DatabaseSizePruneCondition(max_size_kb),
                          new crashpad::AgePruneCondition(max_age_days)),
      mProtectedUuids(protected_uuids) {}

bool RetainedReportsPruneCondition::ShouldPruneReport(
        const crashpad::CrashReportDatabase::Report& report) {
    if (mProtectedUuids.find(report.uuid.ToString()) != mProtectedUuids.end()) {
        return false;
    }
    return mSizeOrAgeCondition.ShouldPruneReport(report);
}

size_t PruneDatabaseWithProtectedUuids(
        crashpad::CrashReportDatabase* db,
        int max_age_days,
        size_t max_size_kb,
        const std::unordered_set<std::string>& protected_uuids) {
    if (db == nullptr) {
        return 0;
    }
    RetainedReportsPruneCondition condition(max_age_days, max_size_kb,
                                            protected_uuids);
    return crashpad::PruneCrashReportDatabase(db, &condition);
}

}  // namespace crashreport
}  // namespace android
