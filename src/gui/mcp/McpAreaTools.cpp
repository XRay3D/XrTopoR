// The server's tools for the copper areas and the keepouts — listed, made, changed —, «Преобразовать проводники в
// области металлизации», the rules of width, clearance and via, and the ECO file for the schematic.
#include <QDir>
#include <QFileInfo>
#include <QUndoStack>
#include <algorithm>
#include <optional>

#include "core/Rules.h"
#include "core/WiresToCopper.h"
#include "core/ZoneFill.h"
#include "gui/MainWindow.h"
#include "gui/mcp/McpTools.h"
#include "gui/mcp/McpUtil.h"
#include "io/BoardIO.h"
#include "io/eco/PcadEco.h"
#include "xr/Version.h"

namespace xr::gui::mcp {

namespace {

const char* const kConnections[] = {"thermal", "solid", "none"};

QJsonArray boxJson(const BBox& bb) { return bb.valid() ? QJsonArray{mm(bb.minX), mm(bb.minY), mm(bb.maxX), mm(bb.maxY)} : QJsonArray{}; }

QJsonArray pointsJson(const std::vector<Vec2>& pts) {
  QJsonArray out;
  for (Vec2 p : pts) out.append(xy(p));
  return out;
}

QJsonObject thermalJson(const ZoneThermal& t) {
  QJsonObject o{{"connection", kConnections[int(t.connection)]}};
  if (t.gap > 0) o["gap_mm"] = mm(t.gap);
  if (t.spoke > 0) o["spoke_mm"] = mm(t.spoke);
  if (t.angle != 0) o["angle"] = t.angle;
  return o;
}

QJsonObject zoneJson(const Board& b, int i, bool outline) {
  const Zone& z = b.zones[size_t(i)];
  BBox bb;
  for (Vec2 p : z.outline) bb.add(p);
  QJsonObject o{{"zone", i},
                {"net", netName(b, z.net)},
                {"layer", layerName(b, z.layer)},
                {"priority", z.priority},
                {"line_width_mm", mm(z.lineWidth)},
                {"clearance_mm", mm(z.useClearance ? z.clearance : b.zoneClearance(z))},
                {"pads", thermalJson(z.pads)},
                {"vias", thermalJson(z.vias)},
                {"poured", !z.filled.empty()},
                {"polygons", int(z.filled.size())},
                {"bbox", boxJson(bb)},
                {"points", int(z.outline.size())}};
  if (!z.name.empty()) o["name"] = qs(z.name);
  if (z.useClearance) o["own_clearance"] = true;
  if (z.solid) o["solid"] = true;
  if (z.open()) o["stripe"] = true;
  if (b.layers[size_t(z.layer)].plane) o["plane"] = true;
  if (outline) o["outline"] = pointsJson(z.outline);
  return o;
}

QJsonObject keepoutJson(const Board& b, int i, bool outline) {
  const Keepout& k = b.keepouts[size_t(i)];
  BBox bb;
  for (const Graphic& g : k.shape) bb.add(g.bbox());
  QJsonObject o{{"keepout", i}, {"bbox", boxJson(bb)}, {"figures", int(k.shape.size())},
                {"area", r::any_of(k.shape, &Keepout::isArea)}};
  if (k.role == Keepout::Role::Place) {
    o["placement"] = k.side == Side::Top ? "top" : k.side == Side::Bottom ? "bottom" : "both";
  } else {
    o["keeps_out"] = k.pour ? "pour" : k.wires && k.vias ? "wires_and_vias" : k.wires ? "wires" : "vias";
    o["layers"] = layerNames(b, k.layers ? k.layers : ~LayerMask(0));
  }
  if (outline) {
    QJsonArray figures;
    for (const Graphic& g : k.shape) figures.append(pointsJson(g.path()));
    o["outlines"] = figures;
  }
  return o;
}

// The figure an area or a keepout is drawn as: `polygon` — three points or more — or `rect` — two opposite corners.
// None: `why` says what is wrong, or that neither is given (`why` empty).
std::optional<Graphic> figureArg(const QJsonObject& a, QString& why) {
  Graphic g;
  g.filled = true;
  if (a.contains("rect")) {
    const QJsonArray r = a.value("rect").toArray();
    if (r.size() != 4) {
      why = "rect: [x1, y1, x2, y2]";
      return std::nullopt;
    }
    const Vec2 p = nmAt(r[0].toDouble(), r[1].toDouble()), q = nmAt(r[2].toDouble(), r[3].toDouble());
    if (p.x == q.x || p.y == q.y) {
      why = "rect: the corners are on one line";
      return std::nullopt;
    }
    g.kind = GraphicKind::Rect;
    g.a = {std::min(p.x, q.x), std::min(p.y, q.y)};
    g.b = {std::max(p.x, q.x), std::max(p.y, q.y)};
    return g;
  }
  if (a.contains("polygon")) {
    g.kind = GraphicKind::Poly;
    for (auto v : a.value("polygon").toArray()) {
      const QJsonArray p = v.toArray();
      if (p.size() != 2) {
        why = "polygon: points as [x, y]";
        return std::nullopt;
      }
      const Vec2 at = nmAt(p[0].toDouble(), p[1].toDouble());
      if (g.pts.empty() || (g.pts.back() != at && g.pts.front() != at)) g.pts.push_back(at);  // (closed by itself)
    }
    if (g.pts.size() < 3) {
      why = "polygon: three points or more";
      return std::nullopt;
    }
    return g;
  }
  return std::nullopt;
}

// «thermal», «solid», «none». False: none of them (answered).
bool connectionArg(const QJsonObject& a, const char* key, ZoneThermal& t, Reply& reply) {
  if (!a.contains(key)) return true;
  const QString v = a.value(key).toString().toLower();
  for (int i = 0; i < 3; ++i)
    if (v == kConnections[i]) {
      t.connection = PadConnection(i);
      return true;
    }
  reply(Result::fail(QString("%1: thermal, solid or none").arg(key)));
  return false;
}

// The parameters an area has beside its figure, net and layer, from the arguments that name them. False: answered.
bool zoneParams(const Board& b, const QJsonObject& a, Zone& z, Reply& reply) {
  if (a.contains("net")) {
    const QString name = a.value("net").toString();
    z.net = name.isEmpty() ? kNoNet : b.findNet(name.toStdString());
    if (!name.isEmpty() && z.net < 0) {
      reply(Result::fail(QString("No net %1").arg(name)));
      return false;
    }
  }
  if (a.contains("layer")) {
    const LayerId l = copperLayer(b, a.value("layer").toString());
    if (l < 0 || b.layers[size_t(l)].plane) {
      reply(Result::fail(l < 0 ? QString("No copper layer %1").arg(a.value("layer").toString())
                               : QString("%1 is a plane layer: its copper is the plane of its net").arg(a.value("layer").toString())));
      return false;
    }
    z.layer = l;
  }
  if (a.contains("name")) z.name = a.value("name").toString().toStdString();
  if (a.contains("priority")) z.priority = a.value("priority").toInt();
  if (a.contains("line_width_mm")) z.lineWidth = Coord(std::llround(a.value("line_width_mm").toDouble() * kNmPerMm));
  if (a.contains("clearance_mm")) {  // (0 or less: the rules' again)
    const double c = a.value("clearance_mm").toDouble();
    z.useClearance = c > 0;
    z.clearance = c > 0 ? Coord(std::llround(c * kNmPerMm)) : 0;
  }
  if (a.contains("solid")) z.solid = a.value("solid").toBool();
  if (!connectionArg(a, "pads", z.pads, reply) || !connectionArg(a, "vias", z.vias, reply)) return false;
  if (a.contains("thermal_gap_mm")) z.pads.gap = z.vias.gap = Coord(std::llround(a.value("thermal_gap_mm").toDouble() * kNmPerMm));
  if (a.contains("spoke_mm")) z.pads.spoke = z.vias.spoke = Coord(std::llround(a.value("spoke_mm").toDouble() * kNmPerMm));
  if (z.lineWidth < 0 || z.pads.gap < 0 || z.pads.spoke < 0) {
    reply(Result::fail(QString("%1: not negative").arg(z.lineWidth < 0 ? "line_width_mm" : z.pads.gap < 0 ? "thermal_gap_mm" : "spoke_mm")));
    return false;
  }
  return true;
}

// The schema of add_zone and of edit_zone (which names the area first): what an area is made of.
QJsonObject zoneSchema(bool edit) {
  QJsonObject s = schemaOf({
      {"net", "string", "The area's net (\"\": no net)"},
      {"layer", "string", "The copper layer (not a plane layer)", !edit},
      {"polygon", "array<array<number>>", "The outline: points [x, y] in mm, three or more"},
      {"rect", "array<number>", "The outline as a rectangle: [x1, y1, x2, y2]"},
      {"name", "string", "A name for the area"},
      {"priority", "integer", "Of two areas over one place the one of the higher priority has it"},
      {"line_width_mm", "number", "«Толщина линии обводки»: the copper goes half of it past the outline, no neck is narrower"},
      {"clearance_mm", "number", "The area's own clearance to everything (0: the rules')"},
      {"solid", "boolean", "«Сплошная медь»: copper as drawn, nothing cut out of it, never poured"},
      {"pads", "string", "How the pads of the net are joined", false, {{"enum", QJsonArray{"thermal", "solid", "none"}}}},
      {"vias", "string", "How the vias of the net are joined", false, {{"enum", QJsonArray{"thermal", "solid", "none"}}}},
      {"thermal_gap_mm", "number", "The thermal barrier's gap (0: the default)"},
      {"spoke_mm", "number", "The spokes' width (0: the default)"},
      {"pour", "boolean", edit ? "Pour the area, or take its pour off (default: as it was)" : "Pour the area (default true)"},
  });
  if (edit) {
    QJsonObject props = s.value("properties").toObject();
    props["zone"] = schemaOf({{"zone", "integer", "The area's number (zones)"}}).value("properties").toObject().value("zone");
    s["properties"] = props;
    s["required"] = QJsonArray{"zone"};
  }
  return s;
}

// ---------------------------------------------------------------- rules

QString whoText(const RuleNets& n) {
  return n.kind == RuleNets::Kind::All ? QString("all nets") : (n.kind == RuleNets::Kind::Net ? "net " : "group ") + qs(n.name);
}

// Where a new rule for nets of `kind` goes in a list applied in order (a later rule overrides an earlier one): a
// net's own to the end — over everything —, a group's after the rules for all nets and for groups, one for all
// nets after those for all.
template <class Rule, class Who>
size_t ruleSlot(const std::vector<Rule>& list, RuleNets::Kind kind, Who whoOf) {
  if (kind == RuleNets::Kind::Net) return list.size();
  size_t at = 0;
  for (size_t i = 0; i < list.size(); ++i) {
    const RuleNets::Kind k = whoOf(list[i]).kind;
    if (k == RuleNets::Kind::All || (kind == RuleNets::Kind::Group && k == RuleNets::Kind::Group)) at = i + 1;
  }
  return at;
}

// The rule of `list` that `same` finds is taken out and comes back through `change` at its place — a net's own at
// the end, where nothing overrides it —; none: `fresh`, changed, goes where ruleSlot says.
template <class Rule, class Same, class Who, class Change>
void putRule(std::vector<Rule>& list, RuleNets::Kind kind, Same same, Who whoOf, Rule fresh, Change change) {
  auto it = r::find_if(list, same);
  size_t at = 0;
  if (it != list.end()) {
    fresh = *it;
    at = size_t(it - list.begin());
    list.erase(it);
    if (kind == RuleNets::Kind::Net) at = list.size();
  } else {
    at = ruleSlot(list, kind, whoOf);
  }
  fresh.enabled = true;
  change(fresh);
  list.insert(list.begin() + std::ptrdiff_t(at), std::move(fresh));
}

}  // namespace

// ---------------------------------------------------------------- copper areas, keepouts

void Tools::addAreaTools() {
  server_->add({"zones",
                "The copper areas (области металлизации): number, net, layer, priority, the outline's line width, the "
                "clearance (the area's own, or the rules'), how the pads and the vias of the net are joined (thermal, "
                "solid, none), whether it is poured and into how many polygons, its box; `solid`: copper as drawn, "
                "`stripe`: an open line of copper, `plane`: the area of a plane layer. The numbers are positions in the "
                "list: after delete(zones) those behind move down.",
                schemaOf({{"net", "string", "Only the areas of this net"}, {"layer", "string", "Only this copper layer"},
                          {"outline", "boolean", "Give the outline's points too"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  int net = -2;
                  LayerId layer = -1;
                  if (a.contains("net") && (net = b.findNet(a.value("net").toString().toStdString())) < 0) {
                    reply(Result::fail(QString("No net %1").arg(a.value("net").toString())));
                    return;
                  }
                  if (a.contains("layer") && (layer = copperLayer(b, a.value("layer").toString())) < 0) {
                    reply(Result::fail(QString("No copper layer %1").arg(a.value("layer").toString())));
                    return;
                  }
                  QJsonArray list;
                  for (int i = 0; i < int(b.zones.size()); ++i) {
                    const Zone& z = b.zones[size_t(i)];
                    if ((net != -2 && z.net != net) || (layer >= 0 && z.layer != layer)) continue;
                    list.append(zoneJson(b, i, a.value("outline").toBool()));
                  }
                  reply(Result::json(QJsonObject{{"zones", list}, {"total", int(b.zones.size())}}));
                },
                true});

  addEdit({"add_zone",
                "Makes a copper area: its net, its layer and its outline — a polygon or a rectangle, in mm —, and pours it "
                "(pour=false: left unpoured). The pour keeps the clearances from the other nets' copper, the board's edge "
                "and the keepouts, and joins the pads of its net as `pads` says. The line width, unless given, is the "
                "default wire's on the layer. Answers the area as zones lists it. One undo step.",
                zoneSchema(false),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  if (!a.contains("layer")) {
                    reply(Result::fail("layer: the copper layer of the area"));
                    return;
                  }
                  QString why;
                  const auto fig = figureArg(a, why);
                  if (!fig) {
                    reply(Result::fail(why.isEmpty() ? QString("polygon or rect: the outline of the area") : why));
                    return;
                  }
                  Zone z;
                  if (!zoneParams(b, a, z, reply)) return;
                  if (!a.contains("line_width_mm")) z.lineWidth = b.trackWidth(kNoNet, z.layer);
                  z.setShape(*fig);
                  refreshSolidZone(z);
                  Document* doc = w_->document();
                  auto before = doc->beginEdit();
                  b.zones.push_back(std::move(z));
                  const int made = int(b.zones.size()) - 1;
                  if (a.value("pour").toBool(true) && !b.zones[size_t(made)].alwaysCopper()) {
                    ZoneFillOptions only;
                    only.only.push_back(made);
                    fillZones(b, only);
                  }
                  doc->commitEdit(before, tr("Создать область металлизации"));
                  doc->setSelection({{ItemType::Zone, made}}, {});
                  reply(Result::json(zoneJson(b, made, false)));
                }});

  addEdit({"edit_zone",
                "Changes a copper area: any of its net, layer, outline (polygon or rect), priority, line width, clearance, "
                "solid copper, the joining of pads and vias. An area that was poured is poured again as changed (pour: "
                "true pours it, false takes its pour off). Answers the area as zones lists it. One undo step.",
                zoneSchema(true),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  const int zi = a.value("zone").toInt(-1);
                  if (zi < 0 || zi >= int(b.zones.size())) {
                    reply(Result::fail(QString("No zone:%1 (zones lists them)").arg(zi)));
                    return;
                  }
                  if (b.layers[size_t(b.zones[size_t(zi)].layer)].plane) {
                    reply(Result::fail(QString("zone:%1 is the area of a plane layer: it follows the layer's net").arg(zi)));
                    return;
                  }
                  Zone z = b.zones[size_t(zi)];
                  const bool wasSolid = z.solid;
                  QString why;
                  const auto fig = figureArg(a, why);
                  if (!fig && !why.isEmpty()) {
                    reply(Result::fail(why));
                    return;
                  }
                  if (!zoneParams(b, a, z, reply)) return;
                  if (fig) z.setShape(*fig);
                  if (z.open() && z.solid) z.solid = false;  // (a stripe is copper as drawn already)
                  bool pour = !z.filled.empty() && !b.zones[size_t(zi)].alwaysCopper();
                  if (a.contains("pour")) pour = a.value("pour").toBool();
                  if (z.solid != wasSolid || !pour) z.filled.clear();
                  refreshSolidZone(z);
                  Document* doc = w_->document();
                  auto before = doc->beginEdit();
                  b.zones[size_t(zi)] = std::move(z);
                  if (pour && !b.zones[size_t(zi)].alwaysCopper()) {
                    ZoneFillOptions only;
                    only.only.push_back(zi);
                    fillZones(b, only);
                  }
                  doc->commitEdit(before, tr("Изменить область металлизации"));
                  reply(Result::json(zoneJson(b, zi, false)));
                }});

  server_->add({"keepouts",
                "The keepouts (запреты): number, box, and what each keeps out — a routing keepout: wires and vias, wires, "
                "vias, or only the pours (`pour`: a cutout of every copper area there), on its copper layers; a placement "
                "keepout: components on a side. `area` false: a barrier of lines that wires may not cross. The numbers "
                "are positions in the list: after delete(keepouts) those behind move down.",
                schemaOf({{"outline", "boolean", "Give the figures' points too"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  QJsonArray list;
                  for (int i = 0; i < int(b.keepouts.size()); ++i) list.append(keepoutJson(b, i, a.value("outline").toBool()));
                  reply(Result::json(QJsonObject{{"keepouts", list}}));
                },
                true});

  addEdit({"add_keepout",
                "Makes a keepout over a polygon or a rectangle (mm). A routing keepout keeps out of its copper layers "
                "(default: all) what keeps_out names: wires_and_vias (default), wires, vias, or pour — only the copper "
                "areas' pours, wires pass. With `placement` it is a placement keepout instead: no components on that "
                "side. The poured areas of the layers of a keepout of wires or pours are poured again round it. The "
                "wires already there stay: drc tells them. One undo step.",
                schemaOf({{"polygon", "array<array<number>>", "The outline: points [x, y] in mm, three or more"},
                          {"rect", "array<number>", "The outline as a rectangle: [x1, y1, x2, y2]"},
                          {"layers", "array<string>", "The copper layers (default: all)"},
                          {"keeps_out", "string", "", false, {{"enum", QJsonArray{"wires_and_vias", "wires", "vias", "pour"}}}},
                          {"placement", "string", "A placement keepout on this side", false, {{"enum", QJsonArray{"top", "bottom", "both"}}}}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  QString why;
                  const auto fig = figureArg(a, why);
                  if (!fig) {
                    reply(Result::fail(why.isEmpty() ? QString("polygon or rect: the outline of the keepout") : why));
                    return;
                  }
                  Keepout k;
                  k.shape.push_back(*fig);
                  if (a.contains("placement")) {
                    const QString side = a.value("placement").toString().toLower();
                    if (side != "top" && side != "bottom" && side != "both") {
                      reply(Result::fail("placement: top, bottom or both"));
                      return;
                    }
                    k.role = Keepout::Role::Place;
                    k.side = side == "top" ? Side::Top : side == "bottom" ? Side::Bottom : Side::None;
                  } else {
                    const QString what = a.value("keeps_out").toString("wires_and_vias").toLower();
                    if (what != "wires_and_vias" && what != "wires" && what != "vias" && what != "pour") {
                      reply(Result::fail("keeps_out: wires_and_vias, wires, vias or pour"));
                      return;
                    }
                    k.pour = what == "pour";
                    k.wires = what == "wires_and_vias" || what == "wires";
                    k.vias = what == "wires_and_vias" || what == "vias";
                    for (auto v : a.value("layers").toArray()) {
                      const LayerId l = copperLayer(b, v.toString());
                      if (l < 0) {
                        reply(Result::fail(QString("No copper layer %1").arg(v.toString())));
                        return;
                      }
                      k.layers |= LayerMask(1) << l;
                    }
                  }
                  Document* doc = w_->document();
                  auto before = doc->beginEdit();
                  b.keepouts.push_back(k);
                  const int made = int(b.keepouts.size()) - 1;
                  // The pours it cuts give way to it.
                  ZoneFillOptions again;
                  if (k.role == Keepout::Role::Route && (k.wires || k.pour))
                    for (int z = 0; z < int(b.zones.size()); ++z)
                      if (!b.zones[size_t(z)].filled.empty() && !b.zones[size_t(z)].alwaysCopper() && k.onLayer(b.zones[size_t(z)].layer))
                        again.only.push_back(z);
                  if (!again.only.empty()) fillZones(b, again);
                  doc->commitEdit(before, tr("Создать запрет"));
                  doc->setSelection({{ItemType::Keepout, made}}, {});
                  QJsonObject o = keepoutJson(b, made, false);
                  if (!again.only.empty()) o["zones_repoured"] = int(again.only.size());
                  reply(Result::json(o));
                }});

  addEdit({"wires_to_copper",
                "«Преобразовать проводники в области металлизации» (polygonal routing, for power boards): the nets named "
                "— on every layer they have wires on —, or every net with wires on the layers named, get copper areas that "
                "take the room there is round their wires, half way to the neighbours' copper, poured at once. The wires "
                "stay inside their areas. Give `nets` or `layers`. One undo step.",
                schemaOf({{"nets", "array<string>", "These nets"}, {"layers", "array<string>", "Every net with wires on these copper layers"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  WiresToCopper what;
                  for (auto v : a.value("nets").toArray()) {
                    const int n = b.findNet(v.toString().toStdString());
                    if (n < 0) {
                      reply(Result::fail(QString("No net %1").arg(v.toString())));
                      return;
                    }
                    what.nets.push_back(n);
                  }
                  for (auto v : a.value("layers").toArray()) {
                    const LayerId l = copperLayer(b, v.toString());
                    if (l < 0) {
                      reply(Result::fail(QString("No copper layer %1").arg(v.toString())));
                      return;
                    }
                    what.layers.push_back(l);
                  }
                  if (what.nets.empty() == what.layers.empty()) {
                    reply(Result::fail("Give nets or layers (one of the two)"));
                    return;
                  }
                  Document* doc = w_->document();
                  const QString group = tr("Проводники в полигоны");
                  auto before = doc->beginEdit();
                  const WiresToCopperResult r = wiresToCopper(b, what);
                  doc->clearLog(group);
                  if (!r.areas) {
                    const QString said = tr("У выбранных цепей и слоёв нет проводников, вокруг которых есть место для области");
                    doc->addLog({LogMessage::Kind::Info, group, said});
                    reply(Result::json(QJsonObject{{"areas", 0}, {"nets", 0}, {"status", said}}));
                    return;
                  }
                  doc->addLog({LogMessage::Kind::Info, group, tr("Создано областей металлизации: %1, для цепей: %2").arg(r.areas).arg(r.nets)});
                  doc->clearSelection();
                  doc->commitEdit(before, tr("Преобразовать проводники в области металлизации"), false);
                  QJsonArray made;
                  for (int z = int(b.zones.size()) - r.areas; z < int(b.zones.size()); ++z) made.append(zoneJson(b, z, false));
                  reply(Result::json(QJsonObject{{"areas", r.areas}, {"nets", r.nets}, {"zones", made}}));
                }});
}

// ---------------------------------------------------------------- rules, ECO

void Tools::addRuleTools() {
  addEdit({"set_rule",
                "Sets a rule of the design for a net, a group of nets (rules lists the groups) or, with neither named, all "
                "nets — on the copper layers named, else on all: the width wires are laid with (width_mm) and the "
                "narrowest allowed (min_width_mm), the clearance every spot keeps (clearance_mm) and the one kept where "
                "there is room (nominal_clearance_mm: F5-F7 spread the wires to it), the via type (one of rules' "
                "via_types). A design from another CAD gets TopoR's rule lists from its net classes first. The rules "
                "apply in order, a later one overriding: a net's own rule is put last, a group's after those for all "
                "nets; a rule for the same nets and layers is changed in place. The wires already laid keep their width "
                "(F5 re-lays them with the rule's), the pours are not poured again (fill repour). Answers what the net "
                "(or the group's first net, or a net of no rule of its own) now has on each layer. One undo step.",
                schemaOf({{"net", "string", "The rule is for this net"},
                          {"group", "string", "The rule is for this group of nets"},
                          {"layers", "array<string>", "Only on these copper layers (default: all)"},
                          {"width_mm", "number", "The width of the wires"},
                          {"min_width_mm", "number", "The narrowest a wire may be"},
                          {"clearance_mm", "number", "The clearance to the other nets"},
                          {"nominal_clearance_mm", "number", "The clearance kept where there is room"},
                          {"via_type", "string", "The via type of the nets (its name)"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  RuleNets who;
                  int sample = kNoNet;  // a net the rule is for: what it had, what it has now
                  DesignRules rules = b.rules ? *b.rules : rulesFromBoard(b);
                  if (a.contains("net") && a.contains("group")) {
                    reply(Result::fail("net or group, not both"));
                    return;
                  }
                  if (a.contains("net")) {
                    sample = b.findNet(a.value("net").toString().toStdString());
                    if (sample < 0) {
                      reply(Result::fail(QString("No net %1").arg(a.value("net").toString())));
                      return;
                    }
                    who = {RuleNets::Kind::Net, b.nets[size_t(sample)].name};
                  } else if (a.contains("group")) {
                    const std::string name = a.value("group").toString().toStdString();
                    if (!r::contains(rules.netGroups, name, &NetGroup::name)) {
                      QStringList have;
                      for (const NetGroup& g : rules.netGroups) have << qs(g.name);
                      reply(Result::fail(QString("No group of nets %1 (there are: %2)").arg(qs(name), have.isEmpty() ? QString("none") : have.join(", "))));
                      return;
                    }
                    who = {RuleNets::Kind::Group, name};
                    for (const std::string& n : rules.netsOf(name))
                      if (sample < 0) sample = b.findNet(n);
                  }
                  std::vector<std::string> layers;
                  LayerId first = b.topCopper();
                  for (auto v : a.value("layers").toArray()) {
                    const LayerId l = copperLayer(b, v.toString());
                    if (l < 0) {
                      reply(Result::fail(QString("No copper layer %1").arg(v.toString())));
                      return;
                    }
                    if (layers.empty()) first = l;
                    layers.push_back(b.layers[size_t(l)].name);
                  }
                  r::sort(layers);
                  layers.erase(r::unique(layers).begin(), layers.end());
                  auto sameLayers = [&](std::vector<std::string> have, const std::vector<std::string>& groups) {
                    r::sort(have);
                    return groups.empty() && have == layers;
                  };
                  auto nm = [&](const char* key) -> Coord { return a.contains(key) ? Coord(std::llround(a.value(key).toDouble() * kNmPerMm)) : 0; };
                  for (const char* key : {"width_mm", "min_width_mm", "clearance_mm", "nominal_clearance_mm"})
                    if (a.contains(key) && nm(key) <= 0) {
                      reply(Result::fail(QString("%1: above zero").arg(key)));
                      return;
                    }
                  const bool width = a.contains("width_mm") || a.contains("min_width_mm");
                  const bool clearance = a.contains("clearance_mm") || a.contains("nominal_clearance_mm");
                  const bool via = a.contains("via_type");
                  if (!width && !clearance && !via) {
                    reply(Result::fail("Nothing to set: width_mm, min_width_mm, clearance_mm, nominal_clearance_mm or via_type"));
                    return;
                  }
                  if (a.contains("width_mm") && a.contains("min_width_mm") && nm("min_width_mm") > nm("width_mm")) {
                    reply(Result::fail("min_width_mm is above width_mm"));
                    return;
                  }
                  if (a.contains("clearance_mm") && a.contains("nominal_clearance_mm") && nm("clearance_mm") > nm("nominal_clearance_mm")) {
                    reply(Result::fail("clearance_mm is above nominal_clearance_mm"));
                    return;
                  }
                  QStringList set;
                  if (width) {
                    WidthRule fresh{true, layers, who, b.minTrackWidth(sample, first), b.trackWidth(sample, first), {}};
                    putRule(rules.widths, who.kind,
                            [&](const WidthRule& r) { return r.nets == who && sameLayers(r.layers, r.layerGroups); },
                            [](const WidthRule& r) -> const RuleNets& { return r.nets; }, fresh, [&](WidthRule& r) {
                              if (a.contains("width_mm")) r.nom = nm("width_mm");
                              if (a.contains("min_width_mm")) r.min = nm("min_width_mm");
                              // (The one not given follows the one given when it would contradict it.)
                              if (!a.contains("min_width_mm") && (r.min <= 0 || r.min > r.nom)) r.min = r.nom;
                              if (!a.contains("width_mm") && r.nom < r.min) r.nom = r.min;
                            });
                    set << "width";
                  }
                  if (clearance) {
                    const RuleNets all;
                    const Coord had = b.clearance(sample, first);
                    ClearanceRule fresh{true, layers, who, all, had, std::max(had, b.clearanceNom(sample, sample, first)), {}};
                    putRule(rules.clearances, who.kind,
                            [&](const ClearanceRule& r) {
                              return ((r.a == who && r.b == all) || (r.a == all && r.b == who)) && sameLayers(r.layers, r.layerGroups);
                            },
                            [](const ClearanceRule& r) -> const RuleNets& { return r.a.kind == RuleNets::Kind::All ? r.b : r.a; }, fresh,
                            [&](ClearanceRule& r) {
                              if (a.contains("clearance_mm")) r.min = nm("clearance_mm");
                              if (a.contains("nominal_clearance_mm")) r.nom = nm("nominal_clearance_mm");
                              if (!a.contains("clearance_mm") && (r.min <= 0 || r.min > r.nom)) r.min = r.nom;
                              if (!a.contains("nominal_clearance_mm") && r.nom < r.min) r.nom = r.min;
                            });
                    set << "clearance";
                  }
                  if (via) {
                    const std::string type = a.value("via_type").toString().toStdString();
                    if (!r::contains(rules.viaTypes, type, &ViaType::name)) {
                      QStringList have;
                      for (const ViaType& t : rules.viaTypes) have << qs(t.name);
                      reply(Result::fail(QString("No via type %1 (there are: %2)").arg(qs(type), have.join(", "))));
                      return;
                    }
                    putRule(rules.vias, who.kind, [&](const ViaRule& r) { return r.nets == who; },
                            [](const ViaRule& r) -> const RuleNets& { return r.nets; }, ViaRule{true, who, type},
                            [&](ViaRule& r) { r.viaType = type; });
                    set << "via";
                  }
                  Document* doc = w_->document();
                  auto before = doc->beginEdit();
                  b.rules = std::move(rules);
                  compileRules(b);
                  doc->invalidateModel();
                  doc->commitEdit(before, tr("Изменить правила"), false);
                  QJsonArray now;
                  for (LayerId l : b.copperLayers())
                    now.append(QJsonObject{{"layer", layerName(b, l)}, {"width_mm", mm(b.trackWidth(sample, l))},
                                           {"min_width_mm", mm(b.minTrackWidth(sample, l))}, {"clearance_mm", mm(b.clearance(sample, l))},
                                           {"nominal_clearance_mm", mm(b.clearanceNom(sample, sample, l))}});
                  QJsonObject o{{"set", QJsonArray::fromStringList(set)}, {"for", whoText(who)}, {"layers", now}};
                  if (sample >= 0) {
                    const NetClass& nc = b.classOf(sample);
                    o["net"] = netName(b, sample);
                    o["via_mm"] = QJsonArray{mm(nc.viaDiameter), mm(nc.viaDrill)};
                  } else {
                    o["via_mm"] = QJsonArray{mm(b.netClasses[0].viaDiameter), mm(b.netClasses[0].viaDrill)};
                  }
                  reply(Result::json(o));
                }});

  addEdit({"eco",
                "What the netlist of the design has other than a base design's — pins and gates swapped (swap), pins "
                "moved to other nets, nets added, removed (remove_single_pin_nets), named anew, components' attributes "
                "changed — and, with `path`, the ECO file of P-CAD that carries it back into the schematic. "
                "`base`: the design before the changes (default: the file of the open design as it "
                "is on the disk — so call this before save, or keep a copy). Each change: its kind — rename_net (a: the "
                "old name, b: the new), add_net, remove_net (a), pin_swap and gate_swap (a, b: the pins «D3-1»; from, to: "
                "the nets they had), pin_net (a: the pin; from, to: its net before and now), attribute (a: the component, "
                "b: the attribute; from, to: its value) — and the lines of the file.",
                schemaOf({{"base", "string", "The design to compare with (absolute path)"},
                          {"path", "string", "Write the ECO file here (absolute path)"}}),
                [this](const QJsonObject& a, Reply reply) {
                  NEED_BOARD;
                  Document* doc = w_->document();
                  const QString baseFile = a.contains("base") ? a.value("base").toString() : doc->path();
                  if (baseFile.isEmpty() || !QFileInfo::exists(baseFile)) {
                    reply(Result::fail(QString("No base design %1").arg(baseFile)));
                    return;
                  }
                  auto base = io::loadBoard(QDir::fromNativeSeparators(baseFile).toStdString());
                  if (!base) {
                    reply(Result::fail(QString("The base design is not read: %1").arg(qs(base.error()))));
                    return;
                  }
                  const std::vector<io::EcoChange> changes = io::netlistDiff(**base, b);
                  static const char* kinds[] = {"rename_net", "add_net", "pin_swap", "gate_swap", "pin_net", "remove_net", "attribute"};
                  QJsonArray list;
                  for (const io::EcoChange& c : changes) {
                    QJsonObject o{{"kind", kinds[int(c.kind)]}, {"a", qs(c.a)}};
                    if (!c.b.empty()) o["b"] = qs(c.b);
                    if (!c.netA.empty()) o["from"] = qs(c.netA);
                    if (!c.netB.empty()) o["to"] = qs(c.netB);
                    QJsonArray lines;
                    for (const std::string& l : c.lines) lines.append(qs(l));
                    o["lines"] = lines;
                    list.append(o);
                  }
                  QJsonObject o{{"base", baseFile}, {"count", int(changes.size())}, {"changes", list}};
                  if (a.contains("path")) {
                    const QString file = a.value("path").toString();
                    if (changes.empty()) {
                      reply(Result::fail("No changes against the base design: nothing to write"));
                      return;
                    }
                    const auto r = io::writePcadEco(file.toStdString(), changes, std::string("XrTopoR ") + XR_VERSION_FULL,
                                                    QDir::toNativeSeparators(doc->path()).toStdString());
                    if (!r) {
                      reply(Result::fail(QString("The ECO file is not written: %1").arg(qs(r.error()))));
                      return;
                    }
                    o["written"] = file;
                  }
                  reply(Result::json(o));
                }});
}

}  // namespace xr::gui::mcp
