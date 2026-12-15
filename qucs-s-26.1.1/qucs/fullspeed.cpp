/*
 * fullspeed.cpp - macOS told that Qucs-S works while a run is under way
 *                 (compiled as Objective-C++ on macOS: CMakeLists.txt)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifdef __APPLE__
#import <Foundation/Foundation.h>
#endif

#include "fullspeed.h"

#include "claudejobs.h"

namespace qucs_s::runs {

namespace jobs = qucs_s::claude::jobs;

namespace {

int g_activities = 0;   // begun and not ended

#ifdef __APPLE__
void* beginActivity()
{
    @autoreleasepool {
        // (The Mac still sleeps by itself where its settings say so.)
        id token = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                                  reason:@"A simulation or a solve is running"];
        ++g_activities;
        return [token retain];
    }
}

void endActivity(void* activity)
{
    @autoreleasepool {
        id token = static_cast<id>(activity);
        [[NSProcessInfo processInfo] endActivity:token];
        [token release];
        --g_activities;
    }
}
#else
void* beginActivity() { return nullptr; }
void endActivity(void*) {}
#endif

/// Whether \a job is work of Qucs-S's under way. (Not one that waits its
/// turn; nor the Claude Code program's tasks, a monitor's among them, which
/// may run for days.)
bool working(const jobs::Job& job)
{
    return !jobs::isOver(job.status) && job.status != jobs::Status::Queued && job.source != QLatin1String("claude-code");
}

} // namespace

FullSpeed::FullSpeed(QObject* parent) : QObject(parent)
{
    const jobs::Registry& registry = jobs::Registry::instance();
    connect(&registry, &jobs::Registry::added, this, &FullSpeed::follow);
    connect(&registry, &jobs::Registry::changed, this, &FullSpeed::follow);
    connect(&registry, &jobs::Registry::removed, this, &FullSpeed::forget);
    for (const jobs::Job& job : registry.jobs())
        if (working(job)) a_running.insert(job.id);
    apply();
}

FullSpeed::~FullSpeed()
{
    if (a_activity != nullptr) endActivity(a_activity);
}

int FullSpeed::activities()
{
    return g_activities;
}

void FullSpeed::follow(const QString& id)
{
    const std::optional<jobs::Job> job = jobs::Registry::instance().job(id);
    if (job && working(*job)) a_running.insert(id);
    else a_running.remove(id);
    apply();
}

void FullSpeed::forget(const QString& id)
{
    a_running.remove(id);
    apply();
}

void FullSpeed::apply()
{
    if (wanted() && a_activity == nullptr) {
        a_activity = beginActivity();
    } else if (!wanted() && a_activity != nullptr) {
        endActivity(a_activity);
        a_activity = nullptr;
    }
}

} // namespace qucs_s::runs
