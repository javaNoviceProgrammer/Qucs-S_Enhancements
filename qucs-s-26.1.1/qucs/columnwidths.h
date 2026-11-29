/*
 * columnwidths.h - a list's columns each resizable by hand, laid out at
 *                  first as its contents and width have them
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_COLUMNWIDTHS_H
#define QUCS_COLUMNWIDTHS_H

class QAbstractItemView;
class QHeaderView;

namespace qucs_s {

/*!
 * \a view's columns (its \a header's sections) each made resizable by hand.
 * Until one is dragged, they are laid out as before: column \a fill takes
 * the width the others leave, each of the others as wide as its contents -
 * again as rows come and go, as the view is resized and as its font or
 * style changes. Once one is dragged they stay as dragged (a handle's
 * double-click: that column as wide as its contents); the header's
 * right-click menu fits them again.
 */
void makeColumnsResizable(QAbstractItemView* view, QHeaderView* header, int fill);

/// Whether \a header's columns are as dragged (not fitted to the view).
bool columnsDragged(const QHeaderView* header);

} // namespace qucs_s

#endif
