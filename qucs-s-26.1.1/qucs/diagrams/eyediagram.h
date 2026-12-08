/*
 * eyediagram.h - the eye diagram of a serial data signal: a transient
 * folded at its unit interval, its traces laid over each other
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef EYEDIAGRAM_H
#define EYEDIAGRAM_H

#include "rectdiagram.h"
#include "eyeanalysis.h"
#include "prbssource.h"

#include <QImage>

#include <functional>

/*!
 * \brief The eye diagram: every graph is a transient - a received data
 *        signal, NRZ or PAM4 - cut a unit interval (UI) apart into windows
 *        of a few UIs and laid over each other, as a sampling oscilloscope
 *        triggered at each bit shows it. The eye's centre is in the middle.
 *        Drawn as a density (how many traces pass each point, in colour) or
 *        as the traces themselves. The UI is given or told from the first
 *        graph's crossings; the settling at the start can be left out.
 *        Beside it, what is measured on each graph (eyeanalysis.h): the
 *        eye's height and width, the jitter, the levels, Q, and how many
 *        UIs go through a mask - with the height, the width, the threshold
 *        and the mask marked in it. The axes, grid, notation, zoom and
 *        legend are those of the Cartesian diagram.
 */
class EyeDiagram : public RectDiagram {
public:
  EyeDiagram(int cx = 0, int cy = 0);

  Diagram* newOne() override;
  static Element* info(QString&, char*&, bool getNewOne = false);

  enum Drawn { Density = 0, Traces = 1 };
  static constexpr int MaxSpan = 8;

  double ui;                 ///< the unit interval; NaN: each graph's PRBS source's Tbit, else told from the crossings
  int span = 2;              ///< the UIs across it, 1 to MaxSpan
  double start;              ///< the eye from this time on (the settling before it left out); NaN: from the start
  int levels = 0;            ///< 2: NRZ, 4: PAM4; 0: as each graph's PRBS source is coded (2 without one)
  double threshold;          ///< NRZ's decision threshold; NaN: halfway between the levels
  int drawn = Density;
  bool measurements = true;  ///< what was measured beside it, and the height, width and threshold marked in it
  double maskWidth;          ///< the mask's width, in UI (0 to 1); NaN: no mask
  double maskHeight;         ///< ... and its height, in the unit of the signal

  /// The eye of each graph (its first curve), as last laid out.
  const QList<qucs_s::eye::Result>& results() const { return m_results; }
  /// The unit interval it is folded at: NaN when there is none (nothing
  /// is drawn) - the first graph's, when the graphs' differ (each is
  /// folded at its own source's Tbit, and the time across it is in UI).
  double foldedUi() const { return m_ui; }
  /// Whether its graphs are folded at different unit intervals.
  bool mixedUi() const { return m_mixed; }
  /// What is written beside it, a line each.
  QStringList measurementLines() const;
  /// \a value in engineering notation with \a unit: "92.51 ps".
  static QString engineering(double value, const QString& unit);

  /// How a diagram finds the PRBS source a trace comes from, whose Tbit is
  /// the UI when none is given (prbssource.cpp installs it for the
  /// application's documents); without one, the crossings tell it.
  using SourceFinder = std::function<qucs_s::prbs::Source(const Diagram*, const QString& variable)>;
  static void setSourceFinder(SourceFinder finder);

  /// The eyes of \a owner's graphs (each one's first curve) as an eye
  /// diagram folds them: at \a ui (NaN: each graph's PRBS source's Tbit,
  /// else the other graphs', else what the crossings of the first with an
  /// eye tell), \a levels 2 or 4 (else as each source is coded).
  struct Folding {
    QList<qucs_s::eye::Result> results;
    double ui = qucs_s::eye::NaN;   ///< the first graph's that has an eye
    bool mixed = false;             ///< the graphs' UIs differ
    QStringList sourceWhy;          ///< each graph's: why a PRBS source there is gives no UI
    QStringList levelsFrom;         ///< each graph's: the source whose coding gave its levels
    QList<qucs_s::dataset::Curve> curves;   ///< each graph's signal (empty with no data): sampledAt() reads it
  };
  static Folding foldingOf(const Diagram* owner, double ui, int levels, const qucs_s::eye::Options& options);

  void getAxisLimits(Graph*) override;
  /// (No right axis.)
  QList<Part> themeParts() const override;
  int calcDiagram() override;
  QRectF readoutsRect(const QFontMetricsF& metrics) const override;

protected:
  QString extraSaveFields() const override;
  void loadExtraFields(const QStringList&) override;
  void calcData(Graph*) override {}   // the traces are painted, folded
  void createAxisLabels() override;
  void paintBehindGraphs(QPainter*) override;
  void paintInFront(QPainter*, const Colors&) override;

private:
  struct Line {
    QString text;
    int graph = -1;    // the graph a heading names (its colour beside it), else -1
  };
  QList<Line> lines() const;
  /// Where the measurements are written: beside the frame, in the
  /// diagram's coordinates (origin at the lower left corner, y downwards).
  QRectF boxRect(const QFontMetricsF& metrics) const;
  QImage render(const QSize& pixels) const;
  /// The width, in pixels of a picture \a pixelsWide across, \a g's
  /// traces are counted in when drawn as a density: its thickness.
  int brushPixels(const Graph* g, int pixelsWide) const;
  void paintMarks(QPainter* painter) const;
  void analyse();

  static SourceFinder& sourceFinder();

  /// \a seconds of graph \a i on the time axis: as they are, or in its UI
  /// when the graphs' UIs differ.
  double axisTime(int i, double seconds) const;

  QList<qucs_s::eye::Result> m_results;
  double m_ui;
  bool m_mixed = false;
  QStringList m_sourceWhy;   // each graph's: why a PRBS source there is gives no UI
  QStringList m_levelsFrom;  // each graph's: the source whose coding gave its levels
  QImage m_image;   // the traces, as last drawn
  quint64 m_generation = 0, m_imageGeneration = ~quint64(0);
  QRgb m_imagePaper = 0;
};

#endif
