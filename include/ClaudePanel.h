/*
 * ClaudePanel.h - a side panel for chatting with Claude, who can see and change the project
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

#ifndef LMMS_GUI_CLAUDE_PANEL_H
#define LMMS_GUI_CLAUDE_PANEL_H

#include <QDockWidget>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QPointer>

class QCheckBox;
class QLabel;
class QNetworkReply;
class QPlainTextEdit;
class QPushButton;
class QTextBrowser;

namespace lmms::gui
{

//! Talks to the Anthropic Messages API and runs the tool calls Claude makes
class ClaudeClient : public QObject
{
	Q_OBJECT
public:
	explicit ClaudeClient(QObject* parent = nullptr);

	//! Start a new turn. A non-empty PNG is attached so Claude can see the window.
	void send(const QString& text, const QByteArray& screenshotPng = {});
	void cancel();
	void reset();
	bool isBusy() const { return m_busy; }

	static QString apiKey();
	static void setApiKey(const QString& key);
	static QString model();
	static void setModel(const QString& model);
	static QString defaultModel();

signals:
	void assistantText(const QString& text);
	void toolUsed(const QString& summary, bool failed);
	void errorOccurred(const QString& message);
	void busyChanged(bool busy);

private:
	void postRequest();
	void onReplyFinished(QNetworkReply* reply);
	void setBusy(bool busy);
	void finishTurn();
	//! Replace screenshots in older messages with a short note, to keep requests small
	void dropOldImages();

	QNetworkAccessManager m_network;
	QPointer<QNetworkReply> m_reply;
	QJsonArray m_messages;
	bool m_busy = false;
	int m_steps = 0;
};


class ClaudePanel : public QDockWidget
{
	Q_OBJECT
public:
	explicit ClaudePanel(QWidget* parent);

protected:
	bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
	void sendOrStop();
	void newChat();
	void openSettings();
	void onAssistantText(const QString& text);
	void onToolUsed(const QString& summary, bool failed);
	void onError(const QString& message);
	void onBusyChanged(bool busy);

private:
	void appendMarkdown(const QString& markdown);
	void showWelcome();

	ClaudeClient* m_client;
	QTextBrowser* m_chat;
	QLabel* m_status;
	QPlainTextEdit* m_input;
	QCheckBox* m_shareScreen;
	QPushButton* m_sendButton;
	QString m_transcript;
};

} // namespace lmms::gui

#endif // LMMS_GUI_CLAUDE_PANEL_H
