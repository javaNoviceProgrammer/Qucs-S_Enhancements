/*
 * test_rf25_edge.cpp - the current across a metal's edge, solved in its
 *                      cross-section (rf25_edge.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <QtTest>

#include "rf25/rf25_edge.h"

#include <array>
#include <cmath>

namespace rf = qucs_s::rf25;

class TestRf25Edge : public QObject
{
    Q_OBJECT

private slots:
    // At a frequency whose skin is many times the metal, the current is
    // even across it: a band loses its own resistance at direct current,
    // |I|^2 / (sigma w t/2), and carries its share of the current.
    void atALowFrequencyTheCurrentIsEven()
    {
        const double sigma = 5.8e7, t = 3e-6;
        const rf::EdgeSolution e = rf::solveEdge(sigma, t, 1e3);
        QVERIFY(e.ok());
        double total = 0;
        for (const auto& i : e.current) total += i.real();
        QVERIFY2(std::abs(total - 0.25) < 1e-9, qPrintable(QString::number(total)));
        for (const double w : {1e-6, 5e-6, 20e-6}) {
            const rf::EdgeBand b = rf::bandOf(e, 0, w);
            const double even = 0.25 * w / e.reach;
            QVERIFY2(std::abs(b.current.real() / even - 1) < 1e-3, qPrintable(QStringLiteral("w %1: %2 of %3").arg(w).arg(b.current.real()).arg(even)));
            const double own = std::norm(b.current) / (sigma * w * t / 2);
            QVERIFY2(std::abs(b.loss / own - 1) < 1e-3, qPrintable(QStringLiteral("w %1: loss %2 of %3").arg(w).arg(b.loss).arg(own)));
        }
    }

    // Many skin depths thick, the current crowds to the edge: a band at the
    // edge loses more than its current spread evenly over its face's strip
    // and its half of the wall at the surface resistance would, and a band
    // as wide far in from the edge loses as an even sheet of its face does.
    void athighFrequencyTheEdgeCrowds()
    {
        const double sigma = 4.1e7, t = 3e-6, f = 30e9;
        const double rs = std::sqrt(M_PI * f * 4e-7 * M_PI / sigma);
        const rf::EdgeSolution e = rf::solveEdge(sigma, t, f);
        QVERIFY(e.ok());
        const double w = 2e-6;
        const rf::EdgeBand atEdge = rf::bandOf(e, 0, w);
        const double evenEdge = rs * std::norm(atEdge.current) / (w + t / 2);
        QVERIFY2(atEdge.loss > 1.05 * evenEdge, qPrintable(QStringLiteral("%1 W/m against an even %2").arg(atEdge.loss).arg(evenEdge)));
        const rf::EdgeBand inside = rf::bandOf(e, 15 * t, 15 * t + w);
        const double evenInside = rs * std::norm(inside.current) / w;
        QVERIFY2(std::abs(inside.loss / evenInside - 1) < 0.05, qPrintable(QStringLiteral("%1 W/m against an even %2").arg(inside.loss).arg(evenInside)));
        // The edge carries more than its share of the current, too.
        QVERIFY(std::abs(atEdge.current) / w > 1.5 * std::abs(inside.current) / w);
    }

    // An edge run's band (edgeRunOf()): at direct current its face's strip
    // alone, each run its own column of the metal; many skin depths thick
    // the wall's part beyond the strip too, so that what it loses on its
    // current stays as the strip narrows - its wall's current does not
    // narrow with it -, where the strip's alone goes as 1/w.
    void anEdgeRunsBandHoldsItsWall()
    {
        const double sigma = 5.8e7, t = 3e-6;
        const rf::EdgeSolution low = rf::solveEdge(sigma, t, 1e3);
        for (const double w : {0.2e-6, 1e-6, 5e-6}) {
            const rf::EdgeBand run = rf::edgeRunOf(low, w), strip = rf::bandOf(low, 0, w);
            QVERIFY2(std::abs(run.loss / strip.loss - 1) < 1e-6 && std::abs(run.current / strip.current - 1.0) < 1e-6,
                     qPrintable(QStringLiteral("w %1: %2 W/m against %3").arg(w).arg(run.loss).arg(strip.loss)));
        }
        const rf::EdgeSolution high = rf::solveEdge(sigma, t, 10e9);
        const auto resistance = [](const rf::EdgeBand& b) { return b.loss / std::norm(b.current); };
        // (Its resistance and current level out at the wall's - within 10 %
        //  from 0.2 to 0.01 µm wide -, where the strip's alone doubles as it
        //  halves under 0.1 µm.)
        const double fine = resistance(rf::edgeRunOf(high, 0.01e-6));
        const double carried = std::abs(rf::edgeRunOf(high, 0.01e-6).current);
        for (const double w : {1e-6, 0.5e-6, 0.2e-6, 0.1e-6, 0.05e-6, 0.02e-6}) {
            const rf::EdgeBand b = rf::edgeRunOf(high, w);
            const double run = resistance(b), strip = resistance(rf::bandOf(high, 0, w));
            QVERIFY2(run < fine && std::abs(b.current) > carried && (w > 0.2e-6 || std::abs(run / fine - 1) < 0.1)
                         && (w > 0.1e-6 || std::abs(strip * w / (resistance(rf::bandOf(high, 0, w / 2)) * w / 2) - 1) < 0.01),
                     qPrintable(QStringLiteral("w %1: %2 Ohm/m and %3 A, at 0.01 µm %4 and %5; the strip's alone %6")
                                    .arg(w).arg(run).arg(std::abs(b.current)).arg(fine).arg(carried).arg(strip)));
        }
        // (Where the strip covers the wall's part, the two are one.)
        const rf::EdgeBand run = rf::edgeRunOf(high, 2 * t), strip = rf::bandOf(high, 0, 2 * t);
        QVERIFY2(std::abs(run.loss / strip.loss - 1) < 1e-12, qPrintable(QStringLiteral("%1 against %2").arg(run.loss).arg(strip.loss)));
    }

    // Made once for a metal and a frequency, and the same when asked again.
    void anEdgeIsSolvedOnceAndKept()
    {
        const auto a = rf::edgeSolution(3.6e7, 6.5e-6, 10e9);
        const auto b = rf::edgeSolution(3.6e7, 6.5e-6, 10e9);
        QVERIFY(a && a->ok());
        QCOMPARE(a.get(), b.get());
        QVERIFY(!rf::solveEdge(0, 1e-6, 1e9).ok());
        QVERIFY(!rf::solveEdge(1e7, 0, 1e9).ok());
        QVERIFY(!rf::solveEdge(1e7, 1e-6, 0).ok());
    }

    // A wall at any angle (a via's, plane 3) is a wall along x turned
    // about its centre: run along x, a wall at y = its centre's (plane 1);
    // along y, one at x = its centre's (plane 2); at 30 degrees, the wall
    // along x seen from the point turned back - on both sides of it, near
    // and far.
    void aWallAtAnyAngleIsAWallAlongXTurned()
    {
        const double x0 = 3e-6, y0 = -2e-6, len = 4e-6, z0 = 1e-6, h = 6e-6;
        rf::ChargePart turned;
        turned.plane = 3;
        turned.x = x0;
        turned.y = y0;
        turned.rect = QRectF(-len / 2, z0, len, h);
        rf::ChargePart alongX;
        alongX.plane = 1;
        alongX.at = y0;
        alongX.rect = QRectF(x0 - len / 2, z0, len, h);
        rf::ChargePart alongY;
        alongY.plane = 2;
        alongY.at = x0;
        alongY.rect = QRectF(y0 - len / 2, z0, len, h);
        const QList<std::array<double, 3>> points{{x0 + 1e-6, y0 + 0.5e-6, 3e-6}, {x0 - 1e-6, y0 - 0.5e-6, 2e-6},
                                                 {x0 + 7e-6, y0 - 3e-6, 9e-6},   {x0 - 0.2e-6, y0 + 20e-6, 4e-6}};
        for (const auto& [x, y, z] : points) {
            turned.at = 0;
            QVERIFY(std::abs(rf::partPotential(turned, x, y, z) / rf::partPotential(alongX, x, y, z) - 1) < 1e-12);
            turned.at = M_PI / 2;
            QVERIFY(std::abs(rf::partPotential(turned, x, y, z) / rf::partPotential(alongY, x, y, z) - 1) < 1e-12);
            turned.at = M_PI / 6;
            const double c = std::cos(-M_PI / 6), sn = std::sin(-M_PI / 6), dx = x - x0, dy = y - y0;
            const double back = rf::partPotential(alongX, x0 + c * dx - sn * dy, y0 + sn * dx + c * dy, z);
            QVERIFY(std::abs(rf::partPotential(turned, x, y, z) / back - 1) < 1e-12);
        }
    }
};

QTEST_GUILESS_MAIN(TestRf25Edge)
#include "test_rf25_edge.moc"
