// The server's tools for what stands between the placement and the wires, and for the high-speed objects: the
// fanouts, the clean-ups, the teardrops; the delays of the signals, the serpents, the zipped differential pairs.
#include <QUndoStack>
#include <algorithm>
#include <optional>

#include "core/Delay.h"
#include "core/DiffPairs.h"
#include "core/Edit.h"
#include "core/Fanouts.h"
#include "core/Serpents.h"
#include "gui/MainWindow.h"
#include "gui/MessagesPanel.h"
#include "gui/mcp/McpTools.h"
#include "gui/mcp/McpUtil.h"
#include "topo/Topology.h"

namespace xr::gui::mcp {

namespace {

// A serpent as the list has it. `run`: its pieces on a single wire (none: it is on the axis of a zipped pair).
QJsonObject serpentJson(const Board& b, int i, const std::optional<SerpentRun>& run) {
  const Serpent& s = b.serpents[size_t(i)];
  QJsonObject o{{"serpent", i}, {"length_mm", mm(s.length)}, {"gap_mm", mm(s.gap)},
                {"heights_mm", QJsonArray{mm(s.h1), mm(s.h2), mm(s.h3), mm(s.h4)}}};
  if (!run) {
    o["on_zipped_pair"] = true;
    return o;
  }
  const SerpentShape shape = serpentShape(run->a, run->b, s, run->width);
  o["net"] = netName(b, run->net);
  o["layer"] = layerName(b, run->layer);
  o["a"] = xy(run->a);
  o["b"] = xy(run->b);
  o["width_mm"] = mm(run->width);
  o["drawn_mm"] = mm(run->drawn);
  o["min_mm"] = mm(shape.minLength);
  o["max_mm"] = mm(shape.maxLength);
  o["pieces"] = int(run->tracks.size());
  return o;
}

QJsonObject zipJson(const Board& b, int i) {
  const ZippedWire& z = b.zips[size_t(i)];
  double length = 0;
  for (const Track& t : z.axis) length += t.length();
  QJsonObject o{{"zip", i}, {"layer", layerName(b, z.layer)}, {"net_p", netName(b, z.netP)}, {"net_n", netName(b, z.netN)},
                {"conductor_mm", mm(z.condWidth)}, {"gap_mm", mm(z.gap)}, {"length_mm", mm(length)}};
  if (z.pair >= 0 && z.pair < int(b.hispeed.diffSignals.size())) o["pair"] = qs(b.hispeed.diffSignals[size_t(z.pair)].name);
  if (z.fixed) o["fixed"] = true;
  o["p_side"] = z.pSide >= 0 ? "left" : "right";  // of the travel from a to b
  if (!z.axis.empty()) {
    o["a"] = xy(z.axis.front().a.v());
    o["b"] = xy(z.axis.back().b.v());
  }
  return o;
}

QJsonArray objectsJson(const std::vector<ObjectSignal>& list) {
  static const char* kinds[] = {"signal", "diff_signal", "group"};
  QJsonArray out;
  for (const ObjectSignal& o : list) out.append(QJsonObject{{"kind", kinds[int(o.kind)]}, {"name", qs(o.name)}});
  return out;
}

// The tracks named by their ids, as indices. False: one is not there (answered).
bool tracksArg(const Board& b, const QJsonObject& a, std::vector<int>& out, Reply& reply) {
  for (auto v : a.value("tracks").toArray()) {
    const int i = trackById(b, uint32_t(v.toInt()));
    if (i < 0) {
      reply(Result::fail(QString("No track:%1").arg(v.toInt())));
      return false;
    }
    out.push_back(i);
  }
  if (out.empty()) {
    reply(Result::fail("tracks: the ids of the pieces (net(geometry=true) or region lists them)"));
    return false;
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------- fanouts, clean-ups, teardrops

void Tools::addCleanupTools() {
  addEdit({"fanouts",
                "«Расставить фанауты»: a via beside every planar pad that cannot be come to on its own layer — the pads of "
                "the BGAs but their two outer rows, and everywhere the pads of the plane layers' nets — joined to the pad "
                "by a short track. To be done after the placement and before autoroute, which then begins and ends its "
                "wires on these vias (autoroute use_fanouts). The poured areas are poured again. Answers the vias placed, "
                "the pads joined, the BGAs, and `blocked` — the pads left without a via for want of room. One undo step.",
                schemaOf({}),
                [this](const QJsonObject&, Reply reply) {
                  NEED_BOARD;
                  const FanoutResult r = w_->placeFanoutsNow();
                  QJsonArray blocked;
                  for (int p : r.blocked)
                    blocked.append(QJsonObject{{"pad", padRef(b, p)}, {"net", netName(b, b.pads[size_t(p)].net)}, {"at", xy(b.pads[size_t(p)].pos.v())}});
                  QJsonObject o{{"vias", r.vias}, {"pads", r.pads}, {"bga_components", r.components}, {"blocked", blocked},
                                {"unused_fanouts", int(findFanouts(b).size())}, {"status", w_->lastHint_}};
                  reply(Result::json(o));
                }});

  addEdit({"remove_single_pin_nets",
                "«Удалить одноконтактные цепи»: the nets of one pin go (the nets after them are numbered anew; names stay). "
                "A net with wires, vias or copper areas, or one a signal goes through, is kept and named in `kept`. One "
                "undo step.",
                schemaOf({}),
                [this](const QJsonObject&, Reply reply) {
                  NEED_BOARD;
                  const edit::SinglePinNets r = w_->removeSinglePinNetsNow();
                  QJsonArray kept;
                  for (const std::string& n : r.skipped) kept.append(qs(n));
                  reply(Result::json(QJsonObject{{"removed", r.removed}, {"kept", kept}, {"nets", int(b.nets.size())}}));
                }});

  addEdit({"remove_excess_vias",
                "«Удалить избыточные переходы»: the vias that join nothing, or wires of one layer only, go. A locked via "
                "stays, and so does a fanout of a net that is not routed yet (its wire is to come). One undo step.",
                schemaOf({}),
                [this](const QJsonObject&, Reply reply) {
                  NEED_BOARD;
                  const int n = w_->removeExcessViasNow();
                  reply(Result::json(QJsonObject{{"removed", n}, {"vias", int(b.vias.size())}}));
                }});

  addEdit({"teardrops",
                "«Капельки»: the wires widen where they come to pads and vias. They are drawn and written to the outputs "
                "from the wires as they lie, not kept as objects. Without `on`: whether they are on and how many there "
                "are (those where a wire runs into a wider one of its net are there always); with it: switches them (one "
                "undo step).",
                schemaOf({{"on", "boolean", "Switch the teardrops on or off"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  Document* doc = w_->document();
                  if (a.contains("on")) w_->setTeardrops(a.value("on").toBool());
                  reply(Result::json(QJsonObject{{"on", b.settings.route.teardrops}, {"teardrops", int(doc->teardrops().size())}}));
                }});
}

// ---------------------------------------------------------------- delays, serpents, differential pairs

void Tools::addHiSpeedTools() {
  server_->add({"delays",
                "The high-speed side of the design as it is routed: every signal with its net, length and delay (a way "
                "from the source pin to the receiver along the wires, through the passive components the signal names; "
                "`routed` false: no such way yet), the delay rules under TopoR's names — a group equal within a "
                "tolerance, a difference of two, a value —, the differential signals with the difference allowed between "
                "their conductors, and `violations`: the rules not kept now, as TopoR words them, with its advice which "
                "signal to make longer or shorter. The values of a rule are ps (`unit` ps) or mm.",
                schemaOf({{"filter", "string", "Signals by name: a part of it, or a pattern with * and ?"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  Document* doc = w_->document();
                  const auto match = matcher(a.value("filter").toString());
                  const std::vector<SignalDelay> delays = signalDelays(b);
                  QJsonArray signalList;
                  for (const SignalDelay& d : delays) {
                    if (!match(qs(d.signal))) continue;
                    QJsonObject o{{"signal", qs(d.signal)}, {"net", netName(b, d.net)}, {"routed", d.routed}, {"at", xy(d.at)}};
                    if (d.routed) {
                      o["length_mm"] = mm(d.length);
                      o["delay_ps"] = std::round(d.ps * 100) / 100;
                    }
                    signalList.append(o);
                  }
                  QJsonArray rules;
                  for (int i = 0; i < int(b.hispeed.delays.size()); ++i) {
                    const DelayRule& r = b.hispeed.delays[size_t(i)];
                    auto value = [&](double v) { return r.time ? std::round(v * 1000) / 1000 : mm(v); };
                    QJsonObject o{{"rule", i}, {"name", delayRuleName(b, i)}, {"enabled", r.enabled}, {"unit", r.time ? "ps" : "mm"}};
                    switch (r.kind) {
                      case DelayRule::Kind::Equal:
                        o["kind"] = "equal";
                        o["tolerance"] = value(r.tolerance);
                        o["objects"] = objectsJson(r.objects);
                        break;
                      case DelayRule::Kind::Constant:
                        o["kind"] = "value";
                        o["value"] = value(r.constant);
                        o["under"] = value(r.toleranceUnder);
                        o["over"] = value(r.toleranceOver);
                        o["objects"] = objectsJson(r.objects);
                        break;
                      case DelayRule::Kind::Relation:
                        o["kind"] = "difference";  // left − right
                        o["value"] = value(r.constant);
                        o["under"] = value(r.toleranceUnder);
                        o["over"] = value(r.toleranceOver);
                        o["left"] = objectsJson(r.left);
                        o["right"] = objectsJson(r.right);
                        break;
                    }
                    rules.append(o);
                  }
                  QJsonArray pairs;
                  for (const DiffSignal& d : b.hispeed.diffSignals)
                    pairs.append(QJsonObject{{"name", qs(d.name)}, {"signal_p", qs(d.signalA)}, {"signal_n", qs(d.signalB)},
                                             {"mismatch_mm", mm(d.mismatch)}, {"impedance", qs(d.impedance)}});
                  QJsonArray violations;
                  for (const DelayViolation& v : checkDelays(b, delays)) {
                    QJsonObject o{{"message", describeDelayViolation(b, doc->unit(), v)}, {"at", xy(v.at)},
                                  {"advice", QJsonArray::fromStringList(delayAdvice(b, doc->unit(), v))}};
                    QJsonArray names{qs(v.shorter)};
                    if (!v.longer.empty()) names.append(qs(v.longer));
                    o["signals"] = names;
                    violations.append(o);
                  }
                  QJsonObject perMm;
                  for (LayerId l : b.copperLayers()) perMm[layerName(b, l)] = std::round(delayPsPerMm(b, l) * 1000) / 1000;
                  reply(Result::json(QJsonObject{{"signals", signalList}, {"rules", rules}, {"diff_signals", pairs},
                                                 {"violations", violations}, {"ps_per_mm", perMm}}));
                },
                true});

  server_->add({"serpents",
                "The serpents («змейки»): a straight fragment of a wire bent to and fro within a trapezoid to make the "
                "wire longer. For each its number, net, layer, the chord's ends `a` and `b`, the length asked of it "
                "(`length_mm`), the length its pieces have (`drawn_mm`), the least (`min_mm`: the chord) and the most its "
                "trapezoid has room for (`max_mm`), the gap between the bends and the trapezoid's four heights over the "
                "chord (at `a` one side, at `a` the other, at `b` that other, at `b` the first). Its pieces are locked "
                "tracks naming it (`serpent` in net(geometry) and region); F5-F7 keep them as drawn.",
                schemaOf({{"net", "string", "Only the serpents of this net"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  int only = kNoNet;
                  if (a.contains("net")) {
                    only = b.findNet(a.value("net").toString().toStdString());
                    if (only < 0) {
                      reply(Result::fail(QString("No net %1").arg(a.value("net").toString())));
                      return;
                    }
                  }
                  const auto runs = serpentRuns(b);
                  QJsonArray list;
                  for (int i = 0; i < int(b.serpents.size()); ++i) {
                    const auto& run = runs[size_t(i)];
                    if (only >= 0 && (!run || run->net != only)) continue;
                    list.append(serpentJson(b, i, run));
                  }
                  reply(Result::json(QJsonObject{{"serpents", list}, {"total", int(b.serpents.size())}}));
                },
                true});

  addEdit({"serpent",
                "One serpent. action=make: the tracks named — straight pieces of one wire on one line, one after another, "
                "not locked, not of a zipped pair — become a serpent (as long as the fragment was, until length_mm asks "
                "for more; the gap two widths of the wire). action=set: the serpent laid anew with another length, gap or "
                "heights; it gets the longest its trapezoid has room for when the length asked does not fit — compare "
                "drawn_mm with length_mm in the answer and raise the heights. action=unmake: the serpent is no more, its "
                "pieces stay as plain tracks (the serpents after it move down by one). The pieces are other tracks after "
                "make and set. One undo step.",
                schemaOf({{"action", "string", "", true, {{"enum", QJsonArray{"make", "set", "unmake"}}}},
                          {"tracks", "array<integer>", "make: the ids of the wire's pieces"},
                          {"serpent", "integer", "set, unmake: the serpent's number (serpents)"},
                          {"length_mm", "number", "The length the serpent's own run is to have"},
                          {"gap_mm", "number", "The clearance between neighbouring bends"},
                          {"height_mm", "number", "The trapezoid's height either side of the chord, the same at both ends"},
                          {"heights_mm", "array<number>", "The four heights, as serpents lists them"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  topo::Topology::assignIds(b);
                  Document* doc = w_->document();
                  const QString act = a.value("action").toString();
                  auto shaped = [&](Serpent& s) {
                    if (a.contains("length_mm")) s.length = a.value("length_mm").toDouble() * kNmPerMm;
                    if (a.contains("gap_mm")) s.gap = a.value("gap_mm").toDouble() * kNmPerMm;
                    if (a.contains("height_mm")) s.h1 = s.h2 = s.h3 = s.h4 = a.value("height_mm").toDouble() * kNmPerMm;
                    if (const QJsonArray h = a.value("heights_mm").toArray(); h.size() == 4) {
                      s.h1 = h[0].toDouble() * kNmPerMm;
                      s.h2 = h[1].toDouble() * kNmPerMm;
                      s.h3 = h[2].toDouble() * kNmPerMm;
                      s.h4 = h[3].toDouble() * kNmPerMm;
                    }
                  };
                  const bool shape = a.contains("length_mm") || a.contains("gap_mm") || a.contains("height_mm") || a.contains("heights_mm");
                  if (a.contains("heights_mm") && a.value("heights_mm").toArray().size() != 4) {
                    reply(Result::fail("heights_mm: four numbers"));
                    return;
                  }
                  for (const char* k : {"length_mm", "gap_mm", "height_mm"})
                    if (a.contains(k) && a.value(k).toDouble() < 0) {
                      reply(Result::fail(QString("%1: not negative").arg(k)));
                      return;
                    }
                  for (auto h : a.value("heights_mm").toArray())
                    if (h.toDouble() < 0) {
                      reply(Result::fail("heights_mm: zero or more"));
                      return;
                    }
                  auto select = [&](int serp) {
                    std::vector<ItemRef> sel;
                    for (int i = 0; i < int(b.tracks.size()); ++i)
                      if (b.tracks[size_t(i)].serp == serp && b.tracks[size_t(i)].zip < 0) sel.push_back({ItemType::Track, i});
                    doc->setSelection(sel, {});
                  };
                  if (act == "make") {
                    std::vector<int> tracks;
                    if (!tracksArg(b, a, tracks, reply)) return;
                    doc->clearSelection();
                    auto before = doc->beginEdit();
                    std::string why;
                    const int serp = makeSerpent(b, tracks, &why);
                    if (serp < 0) {  // (nothing changed: makeSerpent checks everything first)
                      reply(Result::fail(QString("Not made into a serpent: %1").arg(qs(why))));
                      return;
                    }
                    if (shape) {
                      Serpent s = b.serpents[size_t(serp)];
                      shaped(s);
                      setSerpent(b, serp, s);  // (refused: the serpent stays as made, the answer shows it)
                    }
                    doc->invalidateModel();
                    doc->commitEdit(before, tr("Преобразовать в змейку"), false);
                    select(serp);
                    reply(Result::json(serpentJson(b, serp, serpentRun(b, serp))));
                    return;
                  }
                  const int serp = a.value("serpent").toInt(-1);
                  if (act != "set" && act != "unmake") {
                    reply(Result::fail("action: make, set or unmake"));
                    return;
                  }
                  if (serp < 0 || serp >= int(b.serpents.size()) || !serpentRun(b, serp)) {
                    reply(Result::fail(QString("No serpent %1 on a single wire (serpents lists them)").arg(serp)));
                    return;
                  }
                  doc->clearSelection();
                  auto before = doc->beginEdit();
                  if (act == "unmake") {
                    unmakeSerpent(b, serp);
                    doc->invalidateModel();
                    doc->commitEdit(before, tr("Преобразовать в проводник"), false);
                    reply(Result::json(QJsonObject{{"unmade", serp}, {"serpents", int(b.serpents.size())}}));
                    return;
                  }
                  if (!shape) {
                    reply(Result::fail("set: length_mm, gap_mm, height_mm or heights_mm"));
                    return;
                  }
                  Serpent s = b.serpents[size_t(serp)];
                  shaped(s);
                  if (!setSerpent(b, serp, s)) {  // (the board is left as it was)
                    reply(Result::fail("The serpent is not laid anew: its wire has no straight piece to lie on"));
                    return;
                  }
                  doc->invalidateModel();
                  doc->commitEdit(before, tr("Изменить змейку"), false);
                  select(serp);
                  reply(Result::json(serpentJson(b, serp, serpentRun(b, serp))));
                }});

  addEdit({"serpents_auto",
                "«Создать змейки»: serpents on the wires of the signals the delay rules find too short — a signal's own "
                "serpents made longer first, then its longest straight pieces made into serpents as high as the copper "
                "round them leaves room for. Goes on while rules are not kept and something can still be made longer; the "
                "poured areas of the serpents' layers are poured again. Answers the serpents made, those made longer and "
                "the rules still not kept (delays tells which, and what they want). One undo step. Route the signals "
                "first: a signal that is not routed is passed by.",
                schemaOf({}),
                [this](const QJsonObject&, Reply reply) {
                  NEED_BOARD;
                  const std::optional<AutoSerpents> r = w_->createSerpents();
                  QJsonObject o{{"made", r ? r->made : 0}, {"raised", r ? r->raised : 0}, {"rules_left", r ? r->left : 0},
                                {"serpents", int(b.serpents.size())}, {"status", w_->lastHint_}};
                  if (!r) o["no_delay_rules"] = true;
                  reply(Result::json(o));
                }});

  addEdit({"diff_pairs",
                "The differential pairs. A pair's two conductors running side by side are «zipped» into a section that is "
                "laid and moved as one wire (its tracks name it: `zip`). action=list (default): the differential signals "
                "and the zipped sections (number, pair, layer, nets, the conductor's width and the gap, the axis's length "
                "and ends, the side of the axis the positive net's conductor runs on). action=restore: «Восстановить дифф. пары проводников» — over the whole board, the conductors "
                "that lie beside each other as the pair's rule has them are zipped (after an autorouting, or a design "
                "from another CAD). action=zip: the tracks named — a chain of each of two nets on one layer — are zipped "
                "(any two nets: of a differential signal as wide and apart as its rule has them, else as wide as the widest "
                "track with the nets' clearance between). action=unzip: the section goes, its conductors stay as plain tracks (the sections after it "
                "move down by one). action=swap_nets: the two conductors of a section take each other's net (against "
                "wires crossing at its end). One undo step each.",
                schemaOf({{"action", "string", "", false, {{"enum", QJsonArray{"list", "restore", "zip", "unzip", "swap_nets"}}}},
                          {"tracks", "array<integer>", "zip: the ids of the two conductors' pieces"},
                          {"zip", "integer", "unzip, swap_nets: the section's number"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  topo::Topology::assignIds(b);
                  Document* doc = w_->document();
                  const QString act = a.value("action").toString("list");
                  auto listed = [&] {
                    QJsonArray pairs, zips;
                    for (const DiffSignal& d : b.hispeed.diffSignals) {
                      QJsonArray nets;
                      for (const std::string& n : b.hispeed.netsOf({ObjectSignal::Kind::DiffSignal, d.name})) nets.append(qs(n));
                      pairs.append(QJsonObject{{"name", qs(d.name)}, {"nets", nets}, {"impedance", qs(d.impedance)}, {"mismatch_mm", mm(d.mismatch)}});
                    }
                    for (int i = 0; i < int(b.zips.size()); ++i) zips.append(zipJson(b, i));
                    return QJsonObject{{"diff_signals", pairs}, {"zipped", zips}};
                  };
                  if (act == "list") {
                    reply(Result::json(listed()));
                    return;
                  }
                  if (act == "restore") {
                    const RestoreResult r = w_->restoreDiffPairsNow();
                    QJsonObject o = listed();
                    o.remove("diff_signals");
                    o["pairs"] = r.pairs;
                    o["sections"] = r.sections;
                    o["status"] = w_->lastHint_;
                    reply(Result::json(o));
                    return;
                  }
                  if (act == "zip") {
                    std::vector<int> tracks;
                    if (!tracksArg(b, a, tracks, reply)) return;
                    doc->clearSelection();
                    auto before = doc->beginEdit();
                    const auto z = zipTracks(b, tracks);
                    if (!z) {  // (nothing changed: zipTracks checks everything first)
                      reply(Result::fail(QString("Not zipped: %1").arg(qs(z.error()))));
                      return;
                    }
                    doc->commitEdit(before, tr("Застегнуть проводники"));
                    reply(Result::json(zipJson(b, *z)));
                    return;
                  }
                  if (act != "unzip" && act != "swap_nets") {
                    reply(Result::fail("action: list, restore, zip, unzip or swap_nets"));
                    return;
                  }
                  const int zip = a.value("zip").toInt(-1);
                  if (zip < 0 || zip >= int(b.zips.size())) {
                    reply(Result::fail(QString("No zipped section %1 (diff_pairs lists them)").arg(zip)));
                    return;
                  }
                  doc->clearSelection();
                  auto before = doc->beginEdit();
                  if (act == "unzip") {
                    unzip(b, zip);
                    doc->commitEdit(before, tr("Расстегнуть проводники"));
                    reply(Result::json(QJsonObject{{"unzipped", zip}, {"zipped", int(b.zips.size())}}));
                    return;
                  }
                  swapZipNets(b, zip);
                  doc->commitEdit(before, tr("Поменять цепи местами"));
                  reply(Result::json(zipJson(b, zip)));
                }});
}

}  // namespace xr::gui::mcp
