/*
 * fullspeed.h - macOS told that Qucs-S works while a run is under way, so
 *               that App Nap does not slow it
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FULLSPEED_H
#define QUCS_FULLSPEED_H

#include <QObject>
#include <QSet>
#include <QString>

namespace qucs_s::runs {

/*!
 * With its windows hidden, covered or the display asleep, macOS takes an
 * application for idle (App Nap) and runs its threads at the lowest
 * priority, on the efficiency cores: a solve left to run took some ten
 * times as long. While a run of Qucs-S is listed in the jobs' Registry as
 * begun and not over - the user's or one of Claude's tools, but not a task
 * of the Claude Code program's own -, this holds one of macOS's activities
 * (NSProcessInfo), and ends it as the last run does. The Mac may still go
 * to sleep by itself, as before.
 *
 * Elsewhere than on macOS it follows the runs and does nothing.
 */
class FullSpeed : public QObject
{
    Q_OBJECT

public:
    explicit FullSpeed(QObject* parent = nullptr);
    ~FullSpeed() override;

    /// Whether a run is under way that is to have full speed.
    bool wanted() const { return !a_running.isEmpty(); }
    /// Whether macOS holds the activity now (never, elsewhere).
    bool held() const { return a_activity != nullptr; }
    /// macOS's activities begun and not ended, every FullSpeed's: as many as
    /// are held. One more goes on until Qucs-S quits, never slowed again.
    static int activities();

private:
    void follow(const QString& id);
    void forget(const QString& id);
    void apply();

    QSet<QString> a_running;      // the jobs under way
    void* a_activity = nullptr;   // macOS's token, retained; null: none held
};

} // namespace qucs_s::runs

#endif // QUCS_FULLSPEED_H
