/*
 * ClaudeTools.cpp - actions the Claude assistant can take inside LMMS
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

#include "ClaudeTools.h"

#include <QApplication>
#include <QBuffer>
#include <QDir>
#include <QDirIterator>
#include <QDomDocument>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QPixmap>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <vector>

#include "AudioBusHandle.h"
#include "AudioEngine.h"
#include "AutomatableModel.h"
#include "ComboBoxModel.h"
#include "ConfigManager.h"
#include "DataFile.h"
#include "Effect.h"
#include "EffectChain.h"
#include "EffectRackView.h"
#include "Engine.h"
#include "GuiApplication.h"
#include "Instrument.h"
#include "InstrumentTrack.h"
#include "MainWindow.h"
#include "MidiClip.h"
#include "Mixer.h"
#include "Note.h"
#include "PatternStore.h"
#include "PianoRoll.h"
#include "Plugin.h"
#include "PluginFactory.h"
#include "ProjectJournal.h"
#include "SampleClip.h"
#include "SampleTrack.h"
#include "Song.h"
#include "SongEditor.h"
#include "TimePos.h"
#include "Track.h"
#include "TrackContainerView.h"
#include "TrackView.h"
#include "EffectControls.h"

namespace lmms::gui
{

namespace
{

//! A quarter note. Positions inside clips are given to Claude in these units.
constexpr int TicksPerBeat = DefaultTicksPerBar / 4;

//! Thrown by tool helpers; turned into an error result for Claude
struct ToolError
{
	QString message;
};

Song* song()
{
	return Engine::getSong();
}

int barTicks()
{
	return song()->ticksPerBar();
}

QString toJsonText(const QJsonObject& obj)
{
	return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

QString toJsonText(const QJsonArray& arr)
{
	return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

ClaudeTools::Result textResult(const QString& text, const QString& summary)
{
	ClaudeTools::Result r;
	r.content.append(QJsonObject{{"type", "text"}, {"text", text}});
	r.summary = summary;
	return r;
}

double round3(double v)
{
	return std::round(v * 1000.0) / 1000.0;
}

// ---------------------------------------------------------------- input helpers

bool has(const QJsonObject& in, const char* key)
{
	return in.contains(key) && !in.value(key).isNull() && !in.value(key).isUndefined();
}

int requireInt(const QJsonObject& in, const char* key)
{
	if (!has(in, key) || !in.value(key).isDouble())
	{
		throw ToolError{QString("Missing or invalid number for \"%1\".").arg(key)};
	}
	return static_cast<int>(std::lround(in.value(key).toDouble()));
}

double requireNumber(const QJsonObject& in, const char* key)
{
	if (!has(in, key) || !in.value(key).isDouble())
	{
		throw ToolError{QString("Missing or invalid number for \"%1\".").arg(key)};
	}
	return in.value(key).toDouble();
}

QString requireString(const QJsonObject& in, const char* key)
{
	const QString s = in.value(key).toString().trimmed();
	if (s.isEmpty())
	{
		throw ToolError{QString("Missing text for \"%1\".").arg(key)};
	}
	return s;
}

int beatsToTicks(double beats)
{
	return static_cast<int>(std::lround(beats * TicksPerBeat));
}

double ticksToBeats(int ticks)
{
	return round3(static_cast<double>(ticks) / TicksPerBeat);
}

//! Bars are numbered from 1 for Claude (and for people)
int barToTicks(double bar)
{
	if (bar < 1) { throw ToolError{"Bars are numbered from 1."}; }
	return static_cast<int>(std::lround((bar - 1.0) * barTicks()));
}

double ticksToBar(int ticks)
{
	return round3(static_cast<double>(ticks) / barTicks() + 1.0);
}

double ticksToBars(int ticks)
{
	return round3(static_cast<double>(ticks) / barTicks());
}

// ---------------------------------------------------------------- pitch helpers

QString pitchName(int key)
{
	static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
	if (key < 0 || key >= NumKeys) { return QString::number(key); }
	return QString("%1%2").arg(names[key % 12]).arg(key / 12 - 1);
}

//! Accepts a MIDI number (60) or a name like "C4", "F#3", "Bb2". Middle C is C4 = 60.
int parsePitch(const QJsonValue& v)
{
	int key = -1;
	if (v.isDouble())
	{
		key = static_cast<int>(std::lround(v.toDouble()));
	}
	else
	{
		static const QRegularExpression re("^([A-Ga-g])([#b]?)(-?\\d+)$");
		const QString s = v.toString().trimmed().replace(QChar(0x266F), '#').replace(QChar(0x266D), 'b');
		const auto m = re.match(s);
		if (!m.hasMatch())
		{
			throw ToolError{QString("Can't read the pitch \"%1\". Use a name like C4, F#3, Bb2 or a MIDI number (60 = middle C).").arg(s)};
		}
		static const int base[] = {9, 11, 0, 2, 4, 5, 7}; // A B C D E F G
		const int letter = m.captured(1).toUpper().at(0).unicode() - 'A';
		int semitone = base[letter];
		if (m.captured(2) == "#") { ++semitone; }
		if (m.captured(2) == "b") { --semitone; }
		key = (m.captured(3).toInt() + 1) * 12 + semitone;
	}
	if (key < 0 || key >= NumKeys)
	{
		throw ToolError{QString("Pitch %1 is outside the playable range (C-1 to G9).").arg(key)};
	}
	return key;
}

// ---------------------------------------------------------------- lookup helpers

Track* trackAt(int index)
{
	const auto& tracks = song()->tracks();
	if (index < 0 || index >= static_cast<int>(tracks.size()))
	{
		throw ToolError{QString("There is no track %1. Track numbers go from 0 to %2; call get_song to see them.")
			.arg(index).arg(static_cast<int>(tracks.size()) - 1)};
	}
	return tracks[index];
}

InstrumentTrack* instrumentTrackAt(int index)
{
	auto it = dynamic_cast<InstrumentTrack*>(trackAt(index));
	if (!it) { throw ToolError{QString("Track %1 is not an instrument track.").arg(index)}; }
	return it;
}

Clip* clipAt(Track* track, int index)
{
	if (index < 0 || index >= track->numOfClips())
	{
		throw ToolError{QString("Track \"%1\" has no clip %2. It has %3 clip(s); call get_song to see them.")
			.arg(track->name()).arg(index).arg(track->numOfClips())};
	}
	return track->getClip(index);
}

MidiClip* midiClipAt(int trackIndex, int clipIndex)
{
	auto clip = dynamic_cast<MidiClip*>(clipAt(trackAt(trackIndex), clipIndex));
	if (!clip) { throw ToolError{"That clip doesn't hold notes."}; }
	return clip;
}

QString trackTypeName(Track::Type type)
{
	switch (type)
	{
	case Track::Type::Instrument: return "instrument";
	case Track::Type::Pattern: return "pattern";
	case Track::Type::Sample: return "sample";
	case Track::Type::Automation:
	case Track::Type::HiddenAutomation: return "automation";
	default: return "other";
	}
}

//! Delete a track the way the Song Editor does: remove its view first, then the track itself.
//! (Deleting only the track leaves the view pointing at freed memory.)
void deleteTrack(Track* track)
{
	if (auto editorWindow = getGUI()->songEditor())
	{
		for (TrackView* view : editorWindow->m_editor->trackViews())
		{
			if (view->getTrack() == track)
			{
				editorWindow->m_editor->deleteTrackView(view);
				return;
			}
		}
	}
	Engine::audioEngine()->requestChangeInModel();
	delete track;
	Engine::audioEngine()->doneChangeInModel();
}

EffectChain* trackEffectChain(Track* track)
{
	if (auto it = dynamic_cast<InstrumentTrack*>(track)) { return it->audioBusHandle()->effects(); }
	if (auto st = dynamic_cast<SampleTrack*>(track)) { return st->audioBusHandle()->effects(); }
	return nullptr;
}

//! target is either a track number or the text "master"
EffectChain* effectChainFor(const QJsonValue& target, QString* label)
{
	if (target.isString() && target.toString().trimmed().toLower() == "master")
	{
		if (label) { *label = "Master"; }
		return &Engine::mixer()->mixerChannel(0)->m_fxChain;
	}
	if (!target.isDouble()) { throw ToolError{"\"target\" must be a track number or \"master\"."}; }
	Track* track = trackAt(static_cast<int>(std::lround(target.toDouble())));
	EffectChain* chain = trackEffectChain(track);
	if (!chain) { throw ToolError{QString("Track \"%1\" can't hold effects.").arg(track->name())}; }
	if (label) { *label = track->name(); }
	return chain;
}

QJsonArray effectNames(EffectChain* chain)
{
	QJsonArray names;
	if (!chain) { return names; }
	for (Effect* e : chain->effects()) { names.append(e->displayName()); }
	return names;
}

//! Effect racks on screen don't watch their chain for changes, so refresh them by hand.
//! Their update() also deletes views of effects that are no longer in the chain.
void refreshEffectRacks(EffectChain* chain)
{
	for (QWidget* w : QApplication::allWidgets())
	{
		auto rack = dynamic_cast<EffectRackView*>(w);
		if (rack && rack->model() == chain) { QMetaObject::invokeMethod(rack, "update"); }
	}
}

Effect* effectAt(EffectChain* chain, int index)
{
	const auto& fx = chain->effects();
	if (index < 0 || index >= static_cast<int>(fx.size()))
	{
		throw ToolError{QString("There is no effect %1 here (it has %2).").arg(index).arg(fx.size())};
	}
	return fx[index];
}

// ---------------------------------------------------------------- sound files

QStringList soundDirs(const QString& kind)
{
	auto cfg = ConfigManager::inst();
	if (kind == "presets") { return {cfg->userPresetsDir(), cfg->factoryPresetsDir()}; }
	if (kind == "samples") { return {cfg->userSamplesDir(), cfg->factorySamplesDir()}; }
	throw ToolError{"\"kind\" must be \"presets\" or \"samples\"."};
}

QStringList soundFilters(const QString& kind)
{
	if (kind == "presets") { return {"*.xpf", "*.xiz"}; }
	return {"*.wav", "*.ogg", "*.flac", "*.mp3", "*.ds", "*.aif", "*.aiff", "*.spx", "*.voc", "*.au", "*.raw"};
}

//! Resolve a path Claude gave (absolute, or relative to the presets/samples folders)
QString resolveSoundFile(const QString& kind, const QString& path)
{
	if (QFileInfo(path).isAbsolute() && QFileInfo::exists(path)) { return path; }
	for (const QString& dir : soundDirs(kind))
	{
		const QString full = QDir(dir).filePath(path);
		if (QFileInfo::exists(full) && QFileInfo(full).isFile()) { return full; }
	}
	throw ToolError{QString("Can't find the %1 file \"%2\". Use list_sound_files to see what's available.")
		.arg(kind == "presets" ? "preset" : "sample", path)};
}

// ---------------------------------------------------------------- plugins

const Plugin::Descriptor* findPlugin(Plugin::Type type, const QString& name)
{
	for (const Plugin::Descriptor* d : getPluginFactory()->descriptors(type))
	{
		if (d->subPluginFeatures) { continue; }
		if (QString(d->name).compare(name, Qt::CaseInsensitive) == 0
			|| QString(d->displayName).compare(name, Qt::CaseInsensitive) == 0)
		{
			return d;
		}
	}
	return nullptr;
}

QJsonArray pluginList(Plugin::Type type)
{
	QJsonArray list;
	for (const Plugin::Descriptor* d : getPluginFactory()->descriptors(type))
	{
		// Plugins that need a sub-plugin key (LADSPA, LV2, VST hosts) aren't offered here
		if (d->subPluginFeatures) { continue; }
		const QString name = d->name;
		if (name == "dummyinstrument" || name == "dummyeffect" || name == "peakcontrollereffect") { continue; }
		list.append(QJsonObject{
			{"id", name},
			{"name", QString(d->displayName)},
			{"description", QString(d->description)}});
	}
	return list;
}

//! Load what Claude asked for (instrument plugin, preset file or sample) into a track.
//! Returns a short description of what was loaded.
QString loadSound(InstrumentTrack* it, const QJsonObject& in)
{
	if (has(in, "preset"))
	{
		const QString file = resolveSoundFile("presets", requireString(in, "preset"));
		const QString ext = QFileInfo(file).suffix().toLower();
		if (ext != "xpf")
		{
			// Other preset formats (ZynAddSubFX .xiz, SoundFonts, ...) are opened by the
			// instrument that understands them, like dropping the file on a track does
			PluginFactory::PluginInfoAndKey piak = getPluginFactory()->pluginSupportingExtension(ext);
			if (piak.isNull())
			{
				throw ToolError{QString("No installed instrument can open .%1 files.").arg(ext)};
			}
			Engine::audioEngine()->requestChangeInModel();
			Instrument* inst = it->loadInstrument(piak.info.name(), &piak.key);
			if (inst) { inst->loadFile(file); }
			Engine::audioEngine()->doneChangeInModel();
			if (!inst) { throw ToolError{QString("LMMS couldn't load the instrument for \"%1\".").arg(file)}; }
			it->setName(QFileInfo(file).completeBaseName());
			return "preset " + QFileInfo(file).completeBaseName();
		}
		DataFile dataFile(file);
		if (dataFile.head().isNull() && dataFile.content().isNull())
		{
			throw ToolError{QString("\"%1\" isn't a preset LMMS can read.").arg(file)};
		}
		Engine::audioEngine()->requestChangeInModel();
		it->replaceInstrument(dataFile);
		Engine::audioEngine()->doneChangeInModel();
		return "preset " + QFileInfo(file).completeBaseName();
	}
	if (has(in, "sample"))
	{
		const QString file = resolveSoundFile("samples", requireString(in, "sample"));
		Engine::audioEngine()->requestChangeInModel();
		Instrument* inst = it->loadInstrument("audiofileprocessor");
		if (inst) { inst->loadFile(file); }
		Engine::audioEngine()->doneChangeInModel();
		if (!inst) { throw ToolError{"The AudioFileProcessor instrument isn't available."}; }
		return "sample " + QFileInfo(file).fileName();
	}
	const QString name = has(in, "instrument") ? requireString(in, "instrument") : QString("tripleoscillator");
	const Plugin::Descriptor* desc = findPlugin(Plugin::Type::Instrument, name);
	if (!desc)
	{
		throw ToolError{QString("There's no instrument called \"%1\". Call list_instruments to see them.").arg(name)};
	}
	Engine::audioEngine()->requestChangeInModel();
	Instrument* inst = it->loadInstrument(desc->name);
	Engine::audioEngine()->doneChangeInModel();
	if (!inst) { throw ToolError{QString("LMMS couldn't load the instrument \"%1\".").arg(name)}; }
	return QString("instrument ") + desc->displayName;
}

// ---------------------------------------------------------------- parameters

std::vector<AutomatableModel*> parameterModels(QObject* owner)
{
	std::vector<AutomatableModel*> out;
	auto add = [&out](AutomatableModel* m) {
		if (!m->displayName().trimmed().isEmpty()) { out.push_back(m); }
	};
	if (auto fx = dynamic_cast<Effect*>(owner))
	{
		// The effect's own knobs first, then its on/off switch and wet/dry mix.
		// The internal auto-quit settings are left out; they only confuse.
		if (fx->controls())
		{
			for (AutomatableModel* m : fx->controls()->findChildren<AutomatableModel*>()) { add(m); }
		}
		for (AutomatableModel* m : fx->findChildren<AutomatableModel*>(QString(), Qt::FindDirectChildrenOnly))
		{
			if (m != fx->autoQuitModel()) { add(m); }
		}
		return out;
	}
	for (AutomatableModel* m : owner->findChildren<AutomatableModel*>()) { add(m); }
	return out;
}

QString describeModel(int id, AutomatableModel* m)
{
	QString line = QString("%1: %2 = ").arg(id).arg(m->displayName());
	if (auto combo = dynamic_cast<ComboBoxModel*>(m))
	{
		QStringList options;
		for (int i = 0; i < combo->size(); ++i) { options << QString("%1=%2").arg(i).arg(combo->itemText(i)); }
		line += QString("%1 (choices: %2)").arg(combo->value()).arg(options.join(", "));
	}
	else if (dynamic_cast<BoolModel*>(m))
	{
		line += QString("%1 (0=off, 1=on)").arg(m->value<float>() > 0.5f ? 1 : 0);
	}
	else
	{
		line += QString("%1 (range %2 to %3)")
			.arg(round3(m->value<float>()))
			.arg(round3(m->minValue<float>()))
			.arg(round3(m->maxValue<float>()));
	}
	if (m->isAutomatedOrControlled()) { line += " [automated]"; }
	return line;
}

//! The object whose parameters get_/set_parameters work on
QObject* parameterOwner(const QJsonObject& in, QString* label)
{
	if (has(in, "effect_index"))
	{
		QString chainLabel;
		EffectChain* chain = effectChainFor(in.value("target"), &chainLabel);
		Effect* fx = effectAt(chain, requireInt(in, "effect_index"));
		if (label) { *label = QString("%1 on %2").arg(fx->displayName(), chainLabel); }
		return fx;
	}
	if (!in.value("target").isDouble())
	{
		throw ToolError{"Give a track number as \"target\" (and \"effect_index\" for an effect, or \"master\" with \"effect_index\")."};
	}
	InstrumentTrack* it = instrumentTrackAt(requireInt(in, "target"));
	if (!it->instrument()) { throw ToolError{"That track has no instrument loaded."}; }
	if (label) { *label = QString("%1 on %2").arg(it->instrument()->displayName(), it->name()); }
	return it->instrument();
}

// ---------------------------------------------------------------- song description

QJsonObject describeTrack(Track* t, int index)
{
	QJsonObject o{
		{"index", index},
		{"name", t->name()},
		{"type", trackTypeName(t->type())},
		{"muted", t->isMuted()},
		{"solo", t->isSolo()}};

	if (auto it = dynamic_cast<InstrumentTrack*>(t))
	{
		o["instrument"] = it->instrument() ? it->instrument()->displayName() : QString("none");
		o["volume"] = round3(it->volumeModel()->value());
		o["pan"] = round3(it->panningModel()->value());
		o["pitch_cents"] = round3(it->pitchModel()->value());
		o["mixer_channel"] = it->mixerChannelModel()->value();
		o["base_note"] = pitchName(it->baseNoteModel()->value());
	}
	if (EffectChain* chain = trackEffectChain(t)) { o["effects"] = effectNames(chain); }

	QJsonArray clips;
	for (int i = 0; i < t->numOfClips(); ++i)
	{
		Clip* c = t->getClip(i);
		QJsonObject co{
			{"index", i},
			{"start_bar", ticksToBar(c->startPosition())},
			{"length_bars", ticksToBars(c->length())}};
		if (!c->name().isEmpty()) { co["name"] = c->name(); }
		if (auto mc = dynamic_cast<MidiClip*>(c)) { co["notes"] = static_cast<int>(mc->notes().size()); }
		if (auto sc = dynamic_cast<SampleClip*>(c)) { co["sample"] = QFileInfo(sc->sampleFile()).fileName(); }
		if (c->isMuted()) { co["muted"] = true; }
		clips.append(co);
	}
	o["clips"] = clips;
	return o;
}

// ---------------------------------------------------------------- tools

ClaudeTools::Result toolGetSong(const QJsonObject&)
{
	Song* s = song();
	QJsonObject o{
		{"tempo_bpm", s->getTempo()},
		{"time_signature", QString("%1/%2").arg(s->getTimeSigModel().getNumerator()).arg(s->getTimeSigModel().getDenominator())},
		{"master_volume", s->masterVolume()},
		{"playing", s->isPlaying()},
		{"length_bars", s->length()},
		{"project_file", s->projectFileName().isEmpty() ? QString("(unsaved)") : QFileInfo(s->projectFileName()).fileName()}};

	QJsonArray tracks;
	const auto& list = s->tracks();
	for (int i = 0; i < static_cast<int>(list.size()); ++i) { tracks.append(describeTrack(list[i], i)); }
	o["tracks"] = tracks;

	QJsonArray patternTracks;
	for (Track* t : Engine::patternStore()->tracks())
	{
		QJsonObject p{{"name", t->name()}, {"type", trackTypeName(t->type())}};
		if (auto it = dynamic_cast<InstrumentTrack*>(t))
		{
			p["instrument"] = it->instrument() ? it->instrument()->displayName() : QString("none");
		}
		patternTracks.append(p);
	}
	o["pattern_editor_tracks_read_only"] = patternTracks;

	QJsonObject master{{"effects", effectNames(&Engine::mixer()->mixerChannel(0)->m_fxChain)}};
	o["master"] = master;

	if (auto pr = getGUI()->pianoRoll(); pr && pr->currentMidiClip())
	{
		const MidiClip* open = pr->currentMidiClip();
		const auto& tl = s->tracks();
		for (int ti = 0; ti < static_cast<int>(tl.size()); ++ti)
		{
			for (int ci = 0; ci < tl[ti]->numOfClips(); ++ci)
			{
				if (tl[ti]->getClip(ci) == open)
				{
					o["piano_roll_open"] = QJsonObject{{"track", ti}, {"clip", ci}};
				}
			}
		}
	}
	return textResult(toJsonText(o), "Looked at the song");
}

ClaudeTools::Result toolGetNotes(const QJsonObject& in)
{
	const int ti = requireInt(in, "track");
	const int ci = requireInt(in, "clip");
	MidiClip* clip = midiClipAt(ti, ci);
	QJsonArray notes;
	int i = 0;
	for (const Note* n : clip->notes())
	{
		notes.append(QJsonObject{
			{"index", i++},
			{"pitch", pitchName(n->key())},
			{"midi", n->key()},
			{"start_beat", ticksToBeats(n->pos())},
			{"length_beats", ticksToBeats(n->length())},
			{"volume", n->getVolume()},
			{"pan", n->getPanning()}});
	}
	QJsonObject o{
		{"track", ti},
		{"clip", ci},
		{"clip_start_bar", ticksToBar(clip->startPosition())},
		{"clip_length_beats", ticksToBeats(clip->length())},
		{"notes", notes}};
	return textResult(toJsonText(o), QString("Read the notes in \"%1\"").arg(clip->getTrack()->name()));
}

ClaudeTools::Result toolSetSong(const QJsonObject& in)
{
	Song* s = song();
	QStringList done;
	if (has(in, "tempo_bpm"))
	{
		const int bpm = std::clamp(requireInt(in, "tempo_bpm"), static_cast<int>(MinTempo), static_cast<int>(MaxTempo));
		s->tempoModel().setValue(bpm);
		done << QString("tempo %1 BPM").arg(bpm);
	}
	if (has(in, "time_signature_numerator") || has(in, "time_signature_denominator"))
	{
		auto& ts = s->getTimeSigModel();
		if (has(in, "time_signature_numerator")) { ts.numeratorModel().setValue(requireInt(in, "time_signature_numerator")); }
		if (has(in, "time_signature_denominator")) { ts.denominatorModel().setValue(requireInt(in, "time_signature_denominator")); }
		done << QString("time signature %1/%2").arg(ts.getNumerator()).arg(ts.getDenominator());
	}
	if (has(in, "master_volume"))
	{
		const int vol = std::clamp(requireInt(in, "master_volume"), 0, 200);
		s->setMasterVolume(vol);
		done << QString("master volume %1%").arg(vol);
	}
	if (done.isEmpty()) { throw ToolError{"Nothing to change was given."}; }
	s->setModified();
	return textResult("Done: " + done.join(", "), "Set " + done.join(", "));
}

ClaudeTools::Result toolListInstruments(const QJsonObject&)
{
	return textResult(toJsonText(pluginList(Plugin::Type::Instrument)), "Checked the instrument list");
}

ClaudeTools::Result toolListEffects(const QJsonObject&)
{
	return textResult(toJsonText(pluginList(Plugin::Type::Effect)), "Checked the effect list");
}

ClaudeTools::Result toolListSoundFiles(const QJsonObject& in)
{
	const QString kind = requireString(in, "kind").toLower();
	const QStringList dirs = soundDirs(kind);
	const QStringList filters = soundFilters(kind);
	const QString folder = in.value("folder").toString().trimmed();
	const QString query = in.value("search").toString().trimmed();

	if (folder.isEmpty() && query.isEmpty())
	{
		// Overview: top-level folders and how many files each holds
		QMap<QString, int> counts;
		for (const QString& dir : dirs)
		{
			for (const QString& sub : QDir(dir).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
			{
				QDirIterator iter(QDir(dir).filePath(sub), filters, QDir::Files, QDirIterator::Subdirectories);
				int n = 0;
				while (iter.hasNext()) { iter.next(); ++n; }
				if (n > 0) { counts[sub] += n; }
			}
		}
		QJsonObject o;
		for (auto it = counts.begin(); it != counts.end(); ++it) { o[it.key()] = it.value(); }
		return textResult("Folders (file counts). Call again with \"folder\" or \"search\" to list files:\n" + toJsonText(o),
			QString("Browsed the %1").arg(kind));
	}

	QStringList files;
	QSet<QString> seen;
	for (const QString& dir : dirs)
	{
		const QString root = folder.isEmpty() ? dir : QDir(dir).filePath(folder);
		if (!QDir(root).exists()) { continue; }
		QDirIterator iter(root, filters, QDir::Files, QDirIterator::Subdirectories);
		while (iter.hasNext())
		{
			const QString full = iter.next();
			const QString rel = QDir(dir).relativeFilePath(full);
			if (!query.isEmpty() && !rel.contains(query, Qt::CaseInsensitive)) { continue; }
			if (seen.contains(rel)) { continue; }
			seen.insert(rel);
			files << rel;
		}
	}
	files.sort(Qt::CaseInsensitive);
	const int total = files.size();
	if (files.size() > 300) { files = files.mid(0, 300); }
	QString text = files.isEmpty() ? QString("No matching files.") : files.join("\n");
	if (total > 300) { text += QString("\n... and %1 more; narrow it with \"folder\" or \"search\".").arg(total - 300); }
	return textResult(text, QString("Browsed the %1").arg(kind));
}

ClaudeTools::Result toolAddInstrumentTrack(const QJsonObject& in)
{
	auto it = dynamic_cast<InstrumentTrack*>(Track::create(Track::Type::Instrument, song()));
	if (!it) { throw ToolError{"LMMS couldn't create the track."}; }
	QString loaded;
	try
	{
		loaded = loadSound(it, in);
	}
	catch (const ToolError&)
	{
		deleteTrack(it);
		throw;
	}
	if (has(in, "name")) { it->setName(requireString(in, "name")); }
	song()->setModified();
	const auto& tracks = song()->tracks();
	const int index = static_cast<int>(std::find(tracks.begin(), tracks.end(), it) - tracks.begin());
	return textResult(QString("Created track %1 \"%2\" with %3.").arg(index).arg(it->name(), loaded),
		QString("Added track \"%1\"").arg(it->name()));
}

ClaudeTools::Result toolChangeInstrument(const QJsonObject& in)
{
	InstrumentTrack* it = instrumentTrackAt(requireInt(in, "track"));
	const QString oldName = it->name();
	const QString loaded = loadSound(it, in);
	// Loading a preset renames the track; keep the user's name unless Claude gives a new one
	it->setName(has(in, "name") ? requireString(in, "name") : oldName);
	song()->setModified();
	return textResult(QString("Track \"%1\" now uses %2.").arg(it->name(), loaded),
		QString("Changed the sound on \"%1\"").arg(it->name()));
}

ClaudeTools::Result toolAddSampleTrack(const QJsonObject& in)
{
	const QString file = resolveSoundFile("samples", requireString(in, "sample"));
	const int pos = has(in, "start_bar") ? barToTicks(requireNumber(in, "start_bar")) : 0;
	auto st = dynamic_cast<SampleTrack*>(Track::create(Track::Type::Sample, song()));
	if (!st) { throw ToolError{"LMMS couldn't create the track."}; }
	Engine::audioEngine()->requestChangeInModel();
	auto clip = static_cast<SampleClip*>(st->createClip(TimePos(pos)));
	clip->setSampleFile(file);
	Engine::audioEngine()->doneChangeInModel();
	st->setName(has(in, "name") ? requireString(in, "name") : QFileInfo(file).completeBaseName());
	song()->setModified();
	const auto& tracks = song()->tracks();
	const int index = static_cast<int>(std::find(tracks.begin(), tracks.end(), st) - tracks.begin());
	return textResult(QString("Created sample track %1 \"%2\" playing %3 from bar %4.")
		.arg(index).arg(st->name(), QFileInfo(file).fileName()).arg(ticksToBar(pos)),
		QString("Added sample track \"%1\"").arg(st->name()));
}

ClaudeTools::Result toolAddClip(const QJsonObject& in)
{
	Track* track = trackAt(requireInt(in, "track"));
	const int pos = barToTicks(requireNumber(in, "start_bar"));

	if (auto st = dynamic_cast<SampleTrack*>(track))
	{
		const QString file = resolveSoundFile("samples", requireString(in, "sample"));
		Engine::audioEngine()->requestChangeInModel();
		auto clip = static_cast<SampleClip*>(st->createClip(TimePos(pos)));
		clip->setSampleFile(file);
		Engine::audioEngine()->doneChangeInModel();
		song()->setModified();
		return textResult(QString("Added clip %1 on track \"%2\".").arg(st->numOfClips() - 1).arg(st->name()),
			QString("Added a sample clip on \"%1\"").arg(st->name()));
	}

	auto it = dynamic_cast<InstrumentTrack*>(track);
	if (!it) { throw ToolError{"Clips can only be added to instrument or sample tracks."}; }
	it->addJournalCheckPoint();
	auto clip = static_cast<MidiClip*>(it->createClip(TimePos(pos)));
	if (has(in, "length_bars"))
	{
		const double bars = requireNumber(in, "length_bars");
		if (bars <= 0) { throw ToolError{"length_bars must be more than 0."}; }
		clip->setAutoResize(false);
		clip->changeLength(TimePos(static_cast<int>(std::lround(bars * barTicks()))));
	}
	if (has(in, "name")) { clip->setName(requireString(in, "name")); }
	song()->setModified();
	const int index = it->numOfClips() - 1;
	return textResult(QString("Added clip %1 on track \"%2\" at bar %3, %4 bar(s) long.")
		.arg(index).arg(it->name()).arg(ticksToBar(pos)).arg(ticksToBars(clip->length())),
		QString("Added a clip on \"%1\"").arg(it->name()));
}

//! Make a non-auto-resizing clip long enough to hold all its notes
void fitClipToNotes(MidiClip* clip)
{
	if (clip->getAutoResize()) { clip->updateLength(); return; }
	int end = 0;
	for (const Note* n : clip->notes()) { end = std::max<int>(end, n->endPos()); }
	if (end > clip->length())
	{
		const int bt = TimePos::ticksPerBar();
		clip->changeLength(TimePos(((end + bt - 1) / bt) * bt));
	}
}

ClaudeTools::Result toolAddNotes(const QJsonObject& in)
{
	const int ti = requireInt(in, "track");
	const int ci = requireInt(in, "clip");
	MidiClip* clip = midiClipAt(ti, ci);
	const QJsonArray list = in.value("notes").toArray();
	if (list.isEmpty()) { throw ToolError{"\"notes\" is empty."}; }

	// Check everything first so a bad note doesn't leave half the notes added
	std::vector<Note> notes;
	for (const QJsonValue& v : list)
	{
		const QJsonObject n = v.toObject();
		const int key = parsePitch(n.value("pitch"));
		const int start = beatsToTicks(requireNumber(n, "start_beat"));
		const int length = beatsToTicks(requireNumber(n, "length_beats"));
		if (start < 0) { throw ToolError{"start_beat can't be negative."}; }
		if (length <= 0) { throw ToolError{"length_beats must be more than 0."}; }
		const int volume = has(n, "volume") ? std::clamp(requireInt(n, "volume"), 0, 200) : DefaultVolume;
		const int pan = has(n, "pan") ? std::clamp(requireInt(n, "pan"), -100, 100) : DefaultPanning;
		notes.emplace_back(TimePos(length), TimePos(start), key, volume, pan);
	}

	clip->addJournalCheckPoint();
	for (const Note& n : notes) { clip->addNote(n, false); }
	fitClipToNotes(clip);
	emit clip->dataChanged();
	song()->setModified();
	return textResult(QString("Added %1 note(s). The clip now has %2 notes.").arg(notes.size()).arg(clip->notes().size()),
		QString("Added %1 note(s) to \"%2\"").arg(notes.size()).arg(clip->getTrack()->name()));
}

ClaudeTools::Result toolEditNotes(const QJsonObject& in)
{
	const int ti = requireInt(in, "track");
	const int ci = requireInt(in, "clip");
	MidiClip* clip = midiClipAt(ti, ci);

	// Indexes refer to the order get_notes returned, captured before anything moves
	const std::vector<Note*> original(clip->notes().begin(), clip->notes().end());
	auto noteAt = [&](int index) -> Note* {
		if (index < 0 || index >= static_cast<int>(original.size()))
		{
			throw ToolError{QString("There's no note %1 (the clip has %2).").arg(index).arg(original.size())};
		}
		return original[index];
	};

	const QJsonArray changes = in.value("changes").toArray();
	QSet<int> toDelete;
	for (const QJsonValue& v : in.value("delete").toArray())
	{
		noteAt(v.toInt(-1));
		toDelete.insert(v.toInt());
	}
	const bool clearAll = in.value("clear_all").toBool(false);
	const int transpose = has(in, "transpose_semitones") ? requireInt(in, "transpose_semitones") : 0;
	const double shift = has(in, "shift_beats") ? requireNumber(in, "shift_beats") : 0.0;
	QSet<int> only;
	for (const QJsonValue& v : in.value("only_indexes").toArray())
	{
		noteAt(v.toInt(-1));
		only.insert(v.toInt());
	}

	// Validate the changes before touching anything
	struct Change { Note* note; int key = -1; int start = -1; int length = -1; int volume = -1; int pan = 1000; };
	std::vector<Change> parsed;
	for (const QJsonValue& v : changes)
	{
		const QJsonObject c = v.toObject();
		Change ch{noteAt(requireInt(c, "index"))};
		if (has(c, "pitch")) { ch.key = parsePitch(c.value("pitch")); }
		if (has(c, "start_beat")) { ch.start = beatsToTicks(requireNumber(c, "start_beat")); if (ch.start < 0) { throw ToolError{"start_beat can't be negative."}; } }
		if (has(c, "length_beats")) { ch.length = beatsToTicks(requireNumber(c, "length_beats")); if (ch.length <= 0) { throw ToolError{"length_beats must be more than 0."}; } }
		if (has(c, "volume")) { ch.volume = std::clamp(requireInt(c, "volume"), 0, 200); }
		if (has(c, "pan")) { ch.pan = std::clamp(requireInt(c, "pan"), -100, 100); }
		parsed.push_back(ch);
	}
	if (parsed.empty() && toDelete.isEmpty() && !clearAll && transpose == 0 && shift == 0.0)
	{
		throw ToolError{"Nothing to change was given."};
	}
	if (transpose != 0)
	{
		for (int i = 0; i < static_cast<int>(original.size()); ++i)
		{
			if (!only.isEmpty() && !only.contains(i)) { continue; }
			const int k = original[i]->key() + transpose;
			if (k < 0 || k >= NumKeys) { throw ToolError{"Transposing would push a note out of range."}; }
		}
	}

	clip->addJournalCheckPoint();
	Engine::audioEngine()->requestChangeInModel();
	if (clearAll)
	{
		clip->clearNotes();
	}
	else
	{
		for (const Change& ch : parsed)
		{
			if (ch.key >= 0) { ch.note->setKey(ch.key); }
			if (ch.start >= 0) { ch.note->setPos(TimePos(ch.start)); }
			if (ch.length > 0) { ch.note->setLength(TimePos(ch.length)); }
			if (ch.volume >= 0) { ch.note->setVolume(ch.volume); }
			if (ch.pan != 1000) { ch.note->setPanning(ch.pan); }
		}
		for (int i = 0; i < static_cast<int>(original.size()); ++i)
		{
			if (!only.isEmpty() && !only.contains(i)) { continue; }
			if (transpose != 0) { original[i]->setKey(original[i]->key() + transpose); }
			if (shift != 0.0)
			{
				original[i]->setPos(TimePos(std::max(0, static_cast<int>(original[i]->pos()) + beatsToTicks(shift))));
			}
		}
		for (int i : toDelete) { clip->removeNote(original[i]); }
		clip->rearrangeAllNotes();
	}
	Engine::audioEngine()->doneChangeInModel();
	fitClipToNotes(clip);
	emit clip->dataChanged();
	song()->setModified();

	QStringList what;
	if (clearAll) { what << "removed all notes"; }
	if (!parsed.empty()) { what << QString("changed %1 note(s)").arg(parsed.size()); }
	if (transpose != 0) { what << QString("transposed %1 semitone(s)").arg(transpose); }
	if (shift != 0.0) { what << QString("shifted %1 beat(s)").arg(shift); }
	if (!toDelete.isEmpty() && !clearAll) { what << QString("deleted %1 note(s)").arg(toDelete.size()); }
	return textResult(QString("Done: %1. The clip now has %2 notes; indexes may have changed, so call get_notes before editing again.")
		.arg(what.join(", ")).arg(clip->notes().size()),
		QString("Edited notes in \"%1\" (%2)").arg(clip->getTrack()->name(), what.join(", ")));
}

ClaudeTools::Result toolEditClip(const QJsonObject& in)
{
	Track* track = trackAt(requireInt(in, "track"));
	Clip* clip = clipAt(track, requireInt(in, "clip"));

	if (in.value("delete").toBool(false))
	{
		track->addJournalCheckPoint();
		{
			auto guard = Engine::audioEngine()->requestChangesGuard();
			track->removeClip(clip);
		}
		clip->deleteLater();
		song()->setModified();
		return textResult("Deleted the clip. Clip numbers on this track have shifted; call get_song before editing again.",
			QString("Deleted a clip on \"%1\"").arg(track->name()));
	}

	QStringList done;
	track->addJournalCheckPoint();
	if (has(in, "duplicate_to_bar"))
	{
		const int pos = barToTicks(requireNumber(in, "duplicate_to_bar"));
		Clip* copy = clip->clone();
		copy->movePosition(TimePos(pos));
		done << QString("copied it to bar %1 (new clip %2)").arg(ticksToBar(pos)).arg(track->numOfClips() - 1);
	}
	if (has(in, "start_bar"))
	{
		const int pos = barToTicks(requireNumber(in, "start_bar"));
		clip->movePosition(TimePos(pos));
		done << QString("moved it to bar %1").arg(ticksToBar(pos));
	}
	if (has(in, "length_bars"))
	{
		const double bars = requireNumber(in, "length_bars");
		if (bars <= 0) { throw ToolError{"length_bars must be more than 0."}; }
		clip->setAutoResize(false);
		clip->changeLength(TimePos(static_cast<int>(std::lround(bars * barTicks()))));
		done << QString("made it %1 bar(s) long").arg(bars);
	}
	if (has(in, "name"))
	{
		clip->setName(requireString(in, "name"));
		done << "renamed it";
	}
	if (has(in, "muted"))
	{
		const bool mute = in.value("muted").toBool();
		if (clip->isMuted() != mute) { clip->toggleMute(); }
		done << (mute ? "muted it" : "unmuted it");
	}
	if (done.isEmpty()) { throw ToolError{"Nothing to change was given."}; }
	song()->setModified();
	return textResult("Done: " + done.join(", ") + ".", QString("Edited a clip on \"%1\"").arg(track->name()));
}

ClaudeTools::Result toolEditTrack(const QJsonObject& in)
{
	const int index = requireInt(in, "track");
	Track* track = trackAt(index);
	const QString name = track->name();

	if (in.value("delete").toBool(false))
	{
		deleteTrack(track);
		song()->setModified();
		return textResult(QString("Deleted track \"%1\". Track numbers after it have shifted down by one.").arg(name),
			QString("Deleted track \"%1\"").arg(name));
	}

	QStringList done;
	if (has(in, "name")) { track->setName(requireString(in, "name")); done << "renamed"; }
	if (has(in, "muted")) { track->setMuted(in.value("muted").toBool()); done << (track->isMuted() ? "muted" : "unmuted"); }
	if (has(in, "solo")) { track->setSolo(in.value("solo").toBool()); done << (track->isSolo() ? "soloed" : "unsoloed"); }
	if (has(in, "volume") || has(in, "pan") || has(in, "pitch_cents"))
	{
		auto it = dynamic_cast<InstrumentTrack*>(track);
		if (!it) { throw ToolError{"Volume, pan and pitch can only be set on instrument tracks here."}; }
		if (has(in, "volume")) { it->volumeModel()->setValue(requireNumber(in, "volume")); done << QString("volume %1").arg(it->volumeModel()->value()); }
		if (has(in, "pan")) { it->panningModel()->setValue(requireNumber(in, "pan")); done << QString("pan %1").arg(it->panningModel()->value()); }
		if (has(in, "pitch_cents")) { it->pitchModel()->setValue(requireNumber(in, "pitch_cents")); done << QString("pitch %1 cents").arg(it->pitchModel()->value()); }
	}
	if (done.isEmpty()) { throw ToolError{"Nothing to change was given."}; }
	song()->setModified();
	return textResult(QString("Track \"%1\": %2.").arg(track->name(), done.join(", ")),
		QString("Changed \"%1\" (%2)").arg(track->name(), done.join(", ")));
}

ClaudeTools::Result toolAddEffect(const QJsonObject& in)
{
	QString label;
	EffectChain* chain = effectChainFor(in.value("target"), &label);
	const QString name = requireString(in, "effect");
	const Plugin::Descriptor* desc = findPlugin(Plugin::Type::Effect, name);
	if (!desc) { throw ToolError{QString("There's no effect called \"%1\". Call list_effects to see them.").arg(name)}; }
	Plugin::Descriptor::SubPluginFeatures::Key key(desc, desc->displayName);
	Effect* fx = Effect::instantiate(desc->name, chain, &key);
	if (!fx) { throw ToolError{QString("LMMS couldn't load the effect \"%1\".").arg(name)}; }
	chain->appendEffect(fx);
	refreshEffectRacks(chain);
	song()->setModified();
	return textResult(QString("Added %1 to %2 as effect %3. Use get_parameters to adjust it.")
		.arg(fx->displayName(), label).arg(chain->effects().size() - 1),
		QString("Added %1 to %2").arg(fx->displayName(), label));
}

ClaudeTools::Result toolRemoveEffect(const QJsonObject& in)
{
	QString label;
	EffectChain* chain = effectChainFor(in.value("target"), &label);
	Effect* fx = effectAt(chain, requireInt(in, "effect_index"));
	const QString name = fx->displayName();
	chain->removeEffect(fx);
	refreshEffectRacks(chain); // removes the on-screen view before the effect itself goes
	fx->deleteLater();
	song()->setModified();
	return textResult(QString("Removed %1 from %2.").arg(name, label), QString("Removed %1 from %2").arg(name, label));
}

ClaudeTools::Result toolGetParameters(const QJsonObject& in)
{
	QString label;
	QObject* owner = parameterOwner(in, &label);
	const auto models = parameterModels(owner);
	QStringList lines;
	lines << QString("Parameters of %1:").arg(label);
	for (int i = 0; i < static_cast<int>(models.size()); ++i) { lines << describeModel(i, models[i]); }
	if (models.empty()) { lines << "(none)"; }
	return textResult(lines.join("\n"), QString("Looked at the settings of %1").arg(label));
}

ClaudeTools::Result toolSetParameters(const QJsonObject& in)
{
	QString label;
	QObject* owner = parameterOwner(in, &label);
	const auto models = parameterModels(owner);
	const QJsonArray values = in.value("values").toArray();
	if (values.isEmpty()) { throw ToolError{"\"values\" is empty."}; }

	std::vector<std::pair<AutomatableModel*, float>> todo;
	for (const QJsonValue& v : values)
	{
		const QJsonObject o = v.toObject();
		AutomatableModel* target = nullptr;
		if (has(o, "id"))
		{
			const int id = requireInt(o, "id");
			if (id < 0 || id >= static_cast<int>(models.size())) { throw ToolError{QString("There's no parameter %1.").arg(id)}; }
			target = models[id];
		}
		else
		{
			const QString name = requireString(o, "name");
			for (AutomatableModel* m : models)
			{
				if (m->displayName().compare(name, Qt::CaseInsensitive) == 0) { target = m; break; }
			}
			if (!target) { throw ToolError{QString("There's no parameter called \"%1\"; use get_parameters for the list.").arg(name)}; }
		}
		todo.emplace_back(target, static_cast<float>(requireNumber(o, "value")));
	}

	QStringList done;
	for (auto& [model, value] : todo)
	{
		model->addJournalCheckPoint();
		model->setValue(value);
		done << QString("%1 = %2").arg(model->displayName()).arg(round3(model->value<float>()));
	}
	song()->setModified();
	return textResult(QString("Set on %1: %2.").arg(label, done.join("; ")),
		QString("Adjusted %1 (%2)").arg(label, done.join("; ")));
}

ClaudeTools::Result toolTransport(const QJsonObject& in)
{
	const QString action = requireString(in, "action").toLower();
	Song* s = song();
	if (action == "stop")
	{
		s->stop();
		return textResult("Stopped.", "Stopped playback");
	}
	if (action == "pause")
	{
		if (s->isPlaying()) { s->togglePause(); }
		return textResult("Paused.", "Paused playback");
	}
	if (action == "play")
	{
		if (!s->isStopped()) { s->stop(); }
		if (has(in, "from_bar"))
		{
			s->getTimeline(Song::PlayMode::Song).setTicks(barToTicks(requireNumber(in, "from_bar")));
		}
		s->playSong();
		return textResult("Playing the song.", "Started playback");
	}
	throw ToolError{"\"action\" must be play, pause or stop."};
}

ClaudeTools::Result toolOpenPianoRoll(const QJsonObject& in)
{
	MidiClip* clip = midiClipAt(requireInt(in, "track"), requireInt(in, "clip"));
	auto pRoll = getGUI()->pianoRoll();
	pRoll->setCurrentMidiClip(clip);
	pRoll->parentWidget()->show();
	pRoll->show();
	pRoll->setFocus();
	return textResult("Opened the clip in the Piano Roll.", QString("Opened \"%1\" in the Piano Roll").arg(clip->getTrack()->name()));
}

ClaudeTools::Result toolScreenshot(const QJsonObject&)
{
	const QByteArray png = ClaudeTools::screenshotPng();
	if (png.isEmpty()) { throw ToolError{"Couldn't capture the window."}; }
	ClaudeTools::Result r;
	r.content.append(QJsonObject{
		{"type", "image"},
		{"source", QJsonObject{
			{"type", "base64"},
			{"media_type", "image/png"},
			{"data", QString::fromLatin1(png.toBase64())}}}});
	r.summary = "Looked at the LMMS window";
	return r;
}

ClaudeTools::Result toolUndo(const QJsonObject& in)
{
	const int steps = has(in, "steps") ? std::clamp(requireInt(in, "steps"), 1, 50) : 1;
	for (int i = 0; i < steps; ++i) { Engine::projectJournal()->undo(); }
	return textResult(QString("Undid %1 step(s). Not every change can be undone; call get_song to check.").arg(steps),
		QString("Undid %1 step(s)").arg(steps));
}

// ---------------------------------------------------------------- definitions

const char* const ToolDefinitionsJson = R"JSON([
{"name":"get_song","description":"Read the whole project: tempo, time signature, every Song Editor track (index, type, instrument, volume 0-200, pan -100..100, effects) and its clips (index, start bar, length, note count), master effects, and which clip is open in the Piano Roll. Call this before changing anything.","input_schema":{"type":"object","properties":{}}},
{"name":"get_notes","description":"List the notes in one clip. Positions are in beats (quarter notes) from the clip's start. Note indexes are used by edit_notes.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"clip":{"type":"integer"}},"required":["track","clip"]}},
{"name":"set_song","description":"Change song-wide settings.","input_schema":{"type":"object","properties":{"tempo_bpm":{"type":"integer","description":"10 to 999"},"time_signature_numerator":{"type":"integer"},"time_signature_denominator":{"type":"integer"},"master_volume":{"type":"integer","description":"0 to 200, 100 is normal"}}}},
{"name":"list_instruments","description":"List the built-in instrument plugins (synths and samplers) with their ids.","input_schema":{"type":"object","properties":{}}},
{"name":"list_effects","description":"List the built-in effect plugins with their ids.","input_schema":{"type":"object","properties":{}}},
{"name":"list_sound_files","description":"Browse the preset and sample libraries. With no folder or search, returns the folder overview. Paths returned can be passed straight to the preset/sample fields of other tools.","input_schema":{"type":"object","properties":{"kind":{"type":"string","enum":["presets","samples"]},"folder":{"type":"string","description":"e.g. TripleOscillator or drums"},"search":{"type":"string","description":"text to match in the path, e.g. kick"}},"required":["kind"]}},
{"name":"add_instrument_track","description":"Add a new instrument track to the Song Editor. Give exactly one of: instrument (plugin id), preset (preset file path) or sample (sample path, loaded into AudioFileProcessor; good for drum hits). Defaults to TripleOscillator.","input_schema":{"type":"object","properties":{"instrument":{"type":"string"},"preset":{"type":"string"},"sample":{"type":"string"},"name":{"type":"string"}}}},
{"name":"change_instrument","description":"Swap the sound on an existing instrument track. Give one of instrument, preset or sample. Keeps the notes.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"instrument":{"type":"string"},"preset":{"type":"string"},"sample":{"type":"string"},"name":{"type":"string"}},"required":["track"]}},
{"name":"add_sample_track","description":"Add an audio track that plays a sample file (e.g. a drum loop) from a given bar.","input_schema":{"type":"object","properties":{"sample":{"type":"string"},"start_bar":{"type":"number","description":"1 = start of the song"},"name":{"type":"string"}},"required":["sample"]}},
{"name":"add_clip","description":"Add an empty clip to a track. On instrument tracks it's a note clip (fill it with add_notes). On sample tracks give a sample to play.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"start_bar":{"type":"number","description":"1 = start of the song"},"length_bars":{"type":"number","description":"Optional; otherwise it grows to fit the notes"},"name":{"type":"string"},"sample":{"type":"string","description":"Sample tracks only"}},"required":["track","start_bar"]}},
{"name":"add_notes","description":"Add notes to a note clip. pitch is a name like C4 (middle C), F#3, Bb2, or a MIDI number. start_beat counts quarter notes from the clip's start (0 = first beat; 0.5 = the 'and'). volume 0-200 (100 normal), pan -100..100.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"clip":{"type":"integer"},"notes":{"type":"array","items":{"type":"object","properties":{"pitch":{"description":"Note name like C4, F#3, Bb2, or a MIDI number"},"start_beat":{"type":"number"},"length_beats":{"type":"number"},"volume":{"type":"integer"},"pan":{"type":"integer"}},"required":["pitch","start_beat","length_beats"]}}},"required":["track","clip","notes"]}},
{"name":"edit_notes","description":"Change notes in a clip. Indexes come from the latest get_notes. You can: change individual notes, delete notes by index, transpose or shift (all notes, or only_indexes), or clear_all.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"clip":{"type":"integer"},"changes":{"type":"array","items":{"type":"object","properties":{"index":{"type":"integer"},"pitch":{"description":"Note name like C4, F#3, Bb2, or a MIDI number"},"start_beat":{"type":"number"},"length_beats":{"type":"number"},"volume":{"type":"integer"},"pan":{"type":"integer"}},"required":["index"]}},"delete":{"type":"array","items":{"type":"integer"}},"transpose_semitones":{"type":"integer"},"shift_beats":{"type":"number"},"only_indexes":{"type":"array","items":{"type":"integer"},"description":"Limit transpose/shift to these notes"},"clear_all":{"type":"boolean"}},"required":["track","clip"]}},
{"name":"edit_clip","description":"Move, resize, rename, mute, copy (duplicate_to_bar) or delete a clip.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"clip":{"type":"integer"},"start_bar":{"type":"number"},"length_bars":{"type":"number"},"name":{"type":"string"},"muted":{"type":"boolean"},"duplicate_to_bar":{"type":"number"},"delete":{"type":"boolean"}},"required":["track","clip"]}},
{"name":"edit_track","description":"Rename, mute, solo, delete a track, or set an instrument track's volume (0-200, 100 normal), pan (-100..100) or pitch (cents).","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"name":{"type":"string"},"muted":{"type":"boolean"},"solo":{"type":"boolean"},"volume":{"type":"number"},"pan":{"type":"number"},"pitch_cents":{"type":"number"},"delete":{"type":"boolean"}},"required":["track"]}},
{"name":"add_effect","description":"Add an effect (id from list_effects, e.g. reverbsc, delay, eq, compressor) to a track's effect chain, or to the master output with target \"master\".","input_schema":{"type":"object","properties":{"target":{"description":"Track index (number) or \"master\""},"effect":{"type":"string"}},"required":["target","effect"]}},
{"name":"remove_effect","description":"Remove an effect from a track's or the master's chain.","input_schema":{"type":"object","properties":{"target":{"description":"Track index (number) or \"master\""},"effect_index":{"type":"integer"}},"required":["target","effect_index"]}},
{"name":"get_parameters","description":"List the knobs and switches of a track's instrument (target = track index), or of an effect (target = track index or \"master\", plus effect_index). Each has an id, current value and range.","input_schema":{"type":"object","properties":{"target":{"description":"Track index (number) or \"master\""},"effect_index":{"type":"integer"}},"required":["target"]}},
{"name":"set_parameters","description":"Turn knobs/switches found with get_parameters. Identify each by id (preferred) or exact name.","input_schema":{"type":"object","properties":{"target":{"description":"Track index (number) or \"master\""},"effect_index":{"type":"integer"},"values":{"type":"array","items":{"type":"object","properties":{"id":{"type":"integer"},"name":{"type":"string"},"value":{"type":"number"}},"required":["value"]}}},"required":["target","values"]}},
{"name":"transport","description":"Play, pause or stop the song. Optionally start playing from a bar.","input_schema":{"type":"object","properties":{"action":{"type":"string","enum":["play","pause","stop"]},"from_bar":{"type":"number"}},"required":["action"]}},
{"name":"open_piano_roll","description":"Open a note clip in the Piano Roll so the user can see and edit it.","input_schema":{"type":"object","properties":{"track":{"type":"integer"},"clip":{"type":"integer"}},"required":["track","clip"]}},
{"name":"take_screenshot","description":"See the LMMS window as the user sees it right now. Use it for questions about what is on screen.","input_schema":{"type":"object","properties":{}}},
{"name":"undo","description":"Undo the last change(s), like Ctrl+Z. Some changes (such as adding or deleting tracks) may not be undoable.","input_schema":{"type":"object","properties":{"steps":{"type":"integer"}}}}
])JSON";

} // namespace

QJsonArray ClaudeTools::definitions()
{
	static const QJsonArray defs = QJsonDocument::fromJson(ToolDefinitionsJson).array();
	return defs;
}

ClaudeTools::Result ClaudeTools::run(const QString& name, const QJsonObject& input)
{
	using Fn = Result (*)(const QJsonObject&);
	static const QMap<QString, Fn> tools{
		{"get_song", toolGetSong},
		{"get_notes", toolGetNotes},
		{"set_song", toolSetSong},
		{"list_instruments", toolListInstruments},
		{"list_effects", toolListEffects},
		{"list_sound_files", toolListSoundFiles},
		{"add_instrument_track", toolAddInstrumentTrack},
		{"change_instrument", toolChangeInstrument},
		{"add_sample_track", toolAddSampleTrack},
		{"add_clip", toolAddClip},
		{"add_notes", toolAddNotes},
		{"edit_notes", toolEditNotes},
		{"edit_clip", toolEditClip},
		{"edit_track", toolEditTrack},
		{"add_effect", toolAddEffect},
		{"remove_effect", toolRemoveEffect},
		{"get_parameters", toolGetParameters},
		{"set_parameters", toolSetParameters},
		{"transport", toolTransport},
		{"open_piano_roll", toolOpenPianoRoll},
		{"take_screenshot", toolScreenshot},
		{"undo", toolUndo}};

	const auto fn = tools.value(name, nullptr);
	if (!fn)
	{
		Result r = textResult(QString("Unknown tool \"%1\".").arg(name), "Tried an unknown action");
		r.isError = true;
		return r;
	}
	try
	{
		return fn(input);
	}
	catch (const ToolError& e)
	{
		Result r = textResult(e.message, "Couldn't do that: " + e.message);
		r.isError = true;
		return r;
	}
}

QByteArray ClaudeTools::screenshotPng()
{
	QWidget* window = getGUI() ? getGUI()->mainWindow() : nullptr;
	if (!window) { return {}; }
	QImage image = window->grab().toImage();
	// The API scales anything larger than ~1.15 megapixels down anyway; do it here to save upload time
	constexpr int maxEdge = 1568;
	if (image.width() > maxEdge || image.height() > maxEdge)
	{
		image = image.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio, Qt::SmoothTransformation);
	}
	QByteArray png;
	QBuffer buffer(&png);
	buffer.open(QIODevice::WriteOnly);
	image.save(&buffer, "PNG");
	return png;
}

} // namespace lmms::gui
