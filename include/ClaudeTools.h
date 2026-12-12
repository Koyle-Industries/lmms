/*
 * ClaudeTools.h - actions the Claude assistant can take inside LMMS
 *
 * This file is part of LMMS - https://lmms.io
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this program (see COPYING); if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA.
 *
 */

#ifndef LMMS_GUI_CLAUDE_TOOLS_H
#define LMMS_GUI_CLAUDE_TOOLS_H

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace lmms::gui
{

//! The set of tools the Claude assistant can call. Every tool runs on the
//! GUI thread, the same way a click in the LMMS interface would.
class ClaudeTools
{
public:
	struct Result
	{
		//! Content blocks for the tool_result (text and/or image blocks)
		QJsonArray content;
		bool isError = false;
		//! Short human-readable line shown in the chat panel
		QString summary;
	};

	//! Tool definitions in the format the Anthropic Messages API expects
	static QJsonArray definitions();

	//! Run one tool call
	static Result run(const QString& name, const QJsonObject& input);

	//! PNG screenshot of the LMMS main window, scaled to fit the API limits
	static QByteArray screenshotPng();
};

} // namespace lmms::gui

#endif // LMMS_GUI_CLAUDE_TOOLS_H
