/*
 * ClaudePanel.cpp - a side panel for chatting with Claude, who can see and change the project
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

#include "ClaudePanel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QTextBrowser>
#include <QVBoxLayout>

#include "ClaudeTools.h"
#include "ConfigManager.h"

namespace lmms::gui
{

namespace
{

constexpr int MaxStepsPerTurn = 40;
constexpr int MaxTokens = 4096;

const char* const ApiUrl = "https://api.anthropic.com/v1/messages";

const char* const SystemPrompt = R"(You are Claude, built into LMMS (an open-source music production program) as a side panel. The person you're talking to is learning to make music and wants to explore. They can ask you questions, and they can ask you to build or change things in their project.

How to work:
- You act directly on the open project with your tools, live, while they watch. Always call get_song before changing anything, and again after deleting tracks or clips, because indexes shift.
- When they ask how to do something, explain how to do it with the LMMS interface (which window, which button, which mouse action) so they learn. Do it for them only if they ask you to, or ask whether they'd like you to.
- When you do make changes, say briefly what you did and where to see or hear it (for example "it's on the new Bass track, bar 1 - press Space to play"), so they can learn from it.
- Keep replies short and plain. Avoid jargon; when you use a music or LMMS term, explain it in a few words the first time.
- Ask before deleting tracks, clips or notes they made, unless they clearly asked for it.
- Use take_screenshot when a question is about what's on their screen, or when you're unsure what they're looking at.

LMMS facts:
- Song Editor: the main timeline; tracks run top to bottom, time left to right in bars. Pattern Editor (Beat/Bassline): a step sequencer whose tracks you can only read. Piano Roll: where notes in a clip are edited. Mixer: volume and effects per channel.
- Positions: bars are numbered from 1. Inside a clip, note positions are in beats (quarter notes) counted from 0. In 4/4, a bar has 4 beats; 16th notes are 0.25 beats.
- Pitches: C4 is middle C (MIDI 60). Volume 100 is normal (0-200); pan is -100 (left) to 100 (right).
- For drums, a simple approach is one instrument track per drum sound, each loaded with a sample (e.g. drums/kick01.ogg via add_instrument_track with "sample"), with notes at the track's base note (shown as base_note in get_song, normally A4), where a sample plays at its natural pitch, placed on the beats where the hit should land. Short lengths like 0.25 beats work well.
- Presets (list_sound_files kind "presets") are ready-made sounds and usually the quickest way to a good sound.
- The user can undo with Ctrl+Z; you have an undo tool too.)";

QString configValue(const QString& key)
{
	return ConfigManager::inst()->value("claude", key);
}

} // namespace

// ======================================================================= ClaudeClient

ClaudeClient::ClaudeClient(QObject* parent) :
	QObject(parent)
{
	connect(&m_network, &QNetworkAccessManager::finished, this, &ClaudeClient::onReplyFinished);
}

QString ClaudeClient::apiKey()
{
	const QString key = configValue("apikey").trimmed();
	return key.isEmpty() ? qEnvironmentVariable("ANTHROPIC_API_KEY").trimmed() : key;
}

void ClaudeClient::setApiKey(const QString& key)
{
	ConfigManager::inst()->setValue("claude", "apikey", key.trimmed());
	ConfigManager::inst()->saveConfigFile();
}

QString ClaudeClient::defaultModel()
{
	return "claude-sonnet-5-5";
}

QString ClaudeClient::model()
{
	const QString m = configValue("model").trimmed();
	return m.isEmpty() ? defaultModel() : m;
}

void ClaudeClient::setModel(const QString& model)
{
	ConfigManager::inst()->setValue("claude", "model", model.trimmed());
	ConfigManager::inst()->saveConfigFile();
}

void ClaudeClient::send(const QString& text, const QByteArray& screenshotPng)
{
	if (m_busy) { return; }
	if (apiKey().isEmpty())
	{
		emit errorOccurred(tr("Add your Anthropic API key first: click Settings at the bottom of this panel."));
		return;
	}

	QJsonArray content;
	if (!screenshotPng.isEmpty())
	{
		content.append(QJsonObject{
			{"type", "image"},
			{"source", QJsonObject{
				{"type", "base64"},
				{"media_type", "image/png"},
				{"data", QString::fromLatin1(screenshotPng.toBase64())}}}});
	}
	content.append(QJsonObject{{"type", "text"}, {"text", text}});
	m_messages.append(QJsonObject{{"role", "user"}, {"content", content}});

	m_steps = 0;
	setBusy(true);
	postRequest();
}

void ClaudeClient::cancel()
{
	if (!m_busy) { return; }
	if (m_reply)
	{
		QNetworkReply* reply = m_reply;
		m_reply = nullptr;
		reply->abort();
	}
	finishTurn();
}

void ClaudeClient::reset()
{
	cancel();
	m_messages = QJsonArray();
}

void ClaudeClient::setBusy(bool busy)
{
	if (m_busy == busy) { return; }
	m_busy = busy;
	emit busyChanged(busy);
}

void ClaudeClient::finishTurn()
{
	// The conversation must alternate user/assistant; close an unanswered user turn
	if (!m_messages.isEmpty() && m_messages.last().toObject().value("role").toString() == "user")
	{
		m_messages.append(QJsonObject{
			{"role", "assistant"},
			{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "(Stopped.)"}}}}});
	}
	setBusy(false);
}

void ClaudeClient::dropOldImages()
{
	// Keep images only in the newest user message
	const int last = m_messages.size() - 1;
	for (int i = 0; i < last; ++i)
	{
		QJsonObject msg = m_messages[i].toObject();
		if (msg.value("role").toString() != "user") { continue; }
		QJsonArray content = msg.value("content").toArray();
		bool changed = false;
		for (int b = 0; b < content.size(); ++b)
		{
			QJsonObject block = content[b].toObject();
			if (block.value("type").toString() == "image")
			{
				content[b] = QJsonObject{{"type", "text"}, {"text", "[earlier screenshot removed]"}};
				changed = true;
			}
			else if (block.value("type").toString() == "tool_result" && block.value("content").isArray())
			{
				QJsonArray inner = block.value("content").toArray();
				bool innerChanged = false;
				for (int k = 0; k < inner.size(); ++k)
				{
					if (inner[k].toObject().value("type").toString() == "image")
					{
						inner[k] = QJsonObject{{"type", "text"}, {"text", "[earlier screenshot removed]"}};
						innerChanged = true;
					}
				}
				if (innerChanged)
				{
					block["content"] = inner;
					content[b] = block;
					changed = true;
				}
			}
		}
		if (changed)
		{
			msg["content"] = content;
			m_messages[i] = msg;
		}
	}
}

void ClaudeClient::postRequest()
{
	dropOldImages();

	QJsonArray tools = ClaudeTools::definitions();
	// Cache the (large, unchanging) system prompt and tool list between requests
	if (!tools.isEmpty())
	{
		QJsonObject lastTool = tools.last().toObject();
		lastTool["cache_control"] = QJsonObject{{"type", "ephemeral"}};
		tools[tools.size() - 1] = lastTool;
	}

	const QJsonObject body{
		{"model", model()},
		{"max_tokens", MaxTokens},
		{"system", QJsonArray{QJsonObject{
			{"type", "text"},
			{"text", QString::fromUtf8(SystemPrompt)},
			{"cache_control", QJsonObject{{"type", "ephemeral"}}}}}},
		{"tools", tools},
		{"messages", m_messages}};

	// ANTHROPIC_BASE_URL lets advanced users route requests through a proxy (the official SDKs honour it too)
	QString url = QString::fromUtf8(ApiUrl);
	const QString baseUrl = qEnvironmentVariable("ANTHROPIC_BASE_URL").trimmed();
	if (!baseUrl.isEmpty()) { url = baseUrl.endsWith('/') ? baseUrl + "v1/messages" : baseUrl + "/v1/messages"; }
	QNetworkRequest request{QUrl(url)};
	request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
	request.setRawHeader("x-api-key", apiKey().toUtf8());
	request.setRawHeader("anthropic-version", "2023-06-01");
	request.setTransferTimeout(180000);

	m_reply = m_network.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void ClaudeClient::onReplyFinished(QNetworkReply* reply)
{
	reply->deleteLater();
	if (reply != m_reply) { return; } // cancelled or stale
	m_reply = nullptr;

	const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
	const QByteArray data = reply->readAll();
	const QJsonObject json = QJsonDocument::fromJson(data).object();

	if (reply->error() != QNetworkReply::NoError || status != 200)
	{
		QString message = json.value("error").toObject().value("message").toString();
		if (message.isEmpty()) { message = reply->errorString(); }
		if (status == 401) { message = tr("The API key was rejected. Check it in Settings. (%1)").arg(message); }
		else if (status == 429) { message = tr("Too many requests or out of credit; wait a moment and try again. (%1)").arg(message); }
		else if (status == 529 || status == 503) { message = tr("Claude is busy right now; try again shortly. (%1)").arg(message); }
		emit errorOccurred(message);
		// Drop the request that failed so the user can simply try again
		if (!m_messages.isEmpty() && m_messages.last().toObject().value("role").toString() == "user")
		{
			// If it was the user's own message, remove it; if it was tool results, close the turn
			const QJsonArray content = m_messages.last().toObject().value("content").toArray();
			const bool isToolResults = !content.isEmpty()
				&& content.first().toObject().value("type").toString() == "tool_result";
			if (!isToolResults) { m_messages.removeLast(); }
		}
		finishTurn();
		return;
	}

	const QJsonArray content = json.value("content").toArray();
	m_messages.append(QJsonObject{{"role", "assistant"}, {"content", content}});

	QJsonArray results;
	for (const QJsonValue& v : content)
	{
		const QJsonObject block = v.toObject();
		const QString type = block.value("type").toString();
		if (type == "text")
		{
			const QString text = block.value("text").toString().trimmed();
			if (!text.isEmpty()) { emit assistantText(text); }
		}
		else if (type == "tool_use")
		{
			const ClaudeTools::Result r = ClaudeTools::run(block.value("name").toString(), block.value("input").toObject());
			emit toolUsed(r.summary, r.isError);
			QJsonObject result{
				{"type", "tool_result"},
				{"tool_use_id", block.value("id").toString()},
				{"content", r.content}};
			if (r.isError) { result["is_error"] = true; }
			results.append(result);
		}
	}

	if (!m_busy) { return; } // the user pressed Stop while tools were running

	const QString stopReason = json.value("stop_reason").toString();
	if (!results.isEmpty())
	{
		m_messages.append(QJsonObject{{"role", "user"}, {"content", results}});
		if (++m_steps >= MaxStepsPerTurn)
		{
			emit errorOccurred(tr("Stopped after %1 steps. Say \"keep going\" to let Claude continue.").arg(MaxStepsPerTurn));
			finishTurn();
			return;
		}
		postRequest();
		return;
	}
	if (stopReason == "max_tokens")
	{
		emit errorOccurred(tr("Claude's reply was cut off for length. Say \"continue\" to get the rest."));
	}
	finishTurn();
}

// ======================================================================= ClaudePanel

ClaudePanel::ClaudePanel(QWidget* parent) :
	QDockWidget(tr("Claude"), parent),
	m_client(new ClaudeClient(this))
{
	setObjectName("claudePanel");
	setFeatures(QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
	setMinimumWidth(280);

	auto body = new QWidget(this);
	auto layout = new QVBoxLayout(body);
	layout->setContentsMargins(6, 6, 6, 6);
	layout->setSpacing(6);

	m_chat = new QTextBrowser(body);
	m_chat->setOpenExternalLinks(true);
	m_chat->setFrameShape(QFrame::NoFrame);
	layout->addWidget(m_chat, 1);

	m_status = new QLabel(body);
	m_status->setWordWrap(true);
	m_status->hide();
	layout->addWidget(m_status);

	m_input = new QPlainTextEdit(body);
	m_input->setPlaceholderText(tr("Ask Claude anything, or ask it to make something... (Enter to send, Shift+Enter for a new line)"));
	m_input->setFixedHeight(80);
	m_input->installEventFilter(this);
	layout->addWidget(m_input);

	m_shareScreen = new QCheckBox(tr("Show Claude my screen with each message"), body);
	m_shareScreen->setChecked(configValue("sharescreen") == "1");
	connect(m_shareScreen, &QCheckBox::toggled, this, [](bool on) {
		ConfigManager::inst()->setValue("claude", "sharescreen", on ? "1" : "0");
	});
	layout->addWidget(m_shareScreen);

	auto buttons = new QHBoxLayout;
	auto newChatButton = new QPushButton(tr("New chat"), body);
	auto settingsButton = new QPushButton(tr("Settings"), body);
	m_sendButton = new QPushButton(tr("Send"), body);
	m_sendButton->setDefault(true);
	buttons->addWidget(newChatButton);
	buttons->addWidget(settingsButton);
	buttons->addStretch(1);
	buttons->addWidget(m_sendButton);
	layout->addLayout(buttons);

	setWidget(body);

	connect(m_sendButton, &QPushButton::clicked, this, &ClaudePanel::sendOrStop);
	connect(newChatButton, &QPushButton::clicked, this, &ClaudePanel::newChat);
	connect(settingsButton, &QPushButton::clicked, this, &ClaudePanel::openSettings);
	connect(m_client, &ClaudeClient::assistantText, this, &ClaudePanel::onAssistantText);
	connect(m_client, &ClaudeClient::toolUsed, this, &ClaudePanel::onToolUsed);
	connect(m_client, &ClaudeClient::errorOccurred, this, &ClaudePanel::onError);
	connect(m_client, &ClaudeClient::busyChanged, this, &ClaudePanel::onBusyChanged);

	showWelcome();
}

void ClaudePanel::showWelcome()
{
	m_transcript.clear();
	QString welcome = tr("**Hi! I'm Claude.** I can see your whole project and change it while you watch.\n\n"
		"Try: *\"What does the Piano Roll do?\"*, *\"Make a simple drum beat at 90 BPM\"*, "
		"*\"Add a bassline that fits my melody\"*, or *\"What am I looking at?\"*\n\n");
	if (ClaudeClient::apiKey().isEmpty())
	{
		welcome += tr("First, click **Settings** below and paste your Anthropic API key.\n\n");
	}
	appendMarkdown(welcome);
}

void ClaudePanel::appendMarkdown(const QString& markdown)
{
	m_transcript += markdown;
	m_chat->setMarkdown(m_transcript);
	m_chat->verticalScrollBar()->setValue(m_chat->verticalScrollBar()->maximum());
}

bool ClaudePanel::eventFilter(QObject* watched, QEvent* event)
{
	if (watched == m_input && event->type() == QEvent::KeyPress)
	{
		auto key = static_cast<QKeyEvent*>(event);
		if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)
			&& !(key->modifiers() & Qt::ShiftModifier))
		{
			if (!m_client->isBusy()) { sendOrStop(); }
			return true;
		}
	}
	return QDockWidget::eventFilter(watched, event);
}

void ClaudePanel::sendOrStop()
{
	if (m_client->isBusy())
	{
		m_client->cancel();
		appendMarkdown(tr("*Stopped.*\n\n"));
		return;
	}
	const QString text = m_input->toPlainText().trimmed();
	if (text.isEmpty()) { return; }
	m_input->clear();

	QString quoted = text;
	quoted.replace("\n", "  \n");
	appendMarkdown(QString("---\n\n**%1:** %2\n\n").arg(tr("You"), quoted));
	m_client->send(text, m_shareScreen->isChecked() ? ClaudeTools::screenshotPng() : QByteArray());
}

void ClaudePanel::newChat()
{
	m_client->reset();
	showWelcome();
}

void ClaudePanel::openSettings()
{
	QDialog dialog(this);
	dialog.setWindowTitle(tr("Claude settings"));
	auto form = new QFormLayout(&dialog);

	auto keyEdit = new QLineEdit(&dialog);
	keyEdit->setEchoMode(QLineEdit::Password);
	keyEdit->setPlaceholderText("sk-ant-...");
	keyEdit->setText(configValue("apikey"));
	keyEdit->setMinimumWidth(320);
	form->addRow(tr("Anthropic API key:"), keyEdit);

	auto modelBox = new QComboBox(&dialog);
	modelBox->setEditable(true);
	modelBox->addItems({"claude-sonnet-5-5", "claude-opus-5-5", "claude-haiku-5-5"});
	modelBox->setCurrentText(ClaudeClient::model());
	form->addRow(tr("Model:"), modelBox);

	auto note = new QLabel(tr("Sonnet is a good balance of cost and quality; Opus is the strongest; Haiku is the cheapest. "
		"Your key is saved in LMMS's settings file on this computer."), &dialog);
	note->setWordWrap(true);
	form->addRow(note);

	auto box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
	connect(box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(box, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	form->addRow(box);

	if (dialog.exec() == QDialog::Accepted)
	{
		ClaudeClient::setApiKey(keyEdit->text());
		ClaudeClient::setModel(modelBox->currentText());
		appendMarkdown(tr("*Settings saved.*\n\n"));
	}
}

void ClaudePanel::onAssistantText(const QString& text)
{
	appendMarkdown(QString("**Claude:** %1\n\n").arg(text));
}

void ClaudePanel::onToolUsed(const QString& summary, bool failed)
{
	appendMarkdown(QString("> %1 %2\n\n").arg(failed ? QString::fromUtf8("⚠") : QString::fromUtf8("✓"), summary));
}

void ClaudePanel::onError(const QString& message)
{
	appendMarkdown(QString("> **%1** %2\n\n").arg(tr("Problem:"), message));
}

void ClaudePanel::onBusyChanged(bool busy)
{
	m_sendButton->setText(busy ? tr("Stop") : tr("Send"));
	m_status->setText(tr("Claude is working..."));
	m_status->setVisible(busy);
}

} // namespace lmms::gui
