#include "gui/MainWindow.h"

#include <set>
#include <QApplication>
#include <QCloseEvent>
#include <QColorDialog>
#include <QDialog>
#include <QDir>
#include <QDesktopServices>
#include <QDockWidget>
#include <QFileDialog>
#include <QFontDatabase>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMenuBar>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QStatusBar>
#include <QStatusTipEvent>
#include <QTableWidget>
#include <QTimer>
#include <QToolBar>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrent>

#include "core/DiffPairs.h"
#include "core/Edit.h"
#include "core/Fanouts.h"
#include "core/Serpents.h"
#include "topo/Sidecar.h"
#include "core/ZoneFill.h"
#include "gui/AboutDialog.h"
#include "gui/AppSettings.h"
#include "gui/AutoplaceWindow.h"
#include "gui/AutorouteWindow.h"
#include "gui/mcp/McpServer.h"
#include "gui/mcp/McpTools.h"
#include "gui/mcp/McpTransports.h"
#include "gui/DesignParamsDialog.h"
#include "gui/DisplayPanel.h"
#include "gui/DrcDialog.h"
#include "gui/MessagesPanel.h"
#include "gui/PropertiesPanel.h"
#include "gui/TextStylesDialog.h"
#include "gui/UpdateCheck.h"
#include "gui/SearchPanel.h"
#include "gui/SettingsDialogs.h"
#include "gui/SmallDialogs.h"
#include "gui/EcoDialog.h"
#include "gui/WiresToCopperDialog.h"
#include "gui/ModeBar.h"
#include "gui/ProgramSettingsDialog.h"
#include "gui/ProjectPanel.h"
#include "gui/Recovery.h"
#include "gui/ToporConfig.h"
#include "io/BoardIO.h"
#include "io/Report.h"
#include "io/gerber/GerberWriter.h"
#include "io/svg/SvgWriter.h"
#include "router/topo/ModelRefine.h"
#include "router/topo/ModelRelax.h"
#include "router/topo/ModelTools.h"
#include "router/topo/Optimizer.h"
#include "router/topo/Refine.h"
#include "router/topo/TopoRouter.h"
#include "xr/Version.h"

// Resources of a static library are registered explicitly (outside any namespace).
static void initGuiResources() { Q_INIT_RESOURCE(icons); }

namespace xr::gui {

namespace {

const QString kBoardFilter = QObject::tr(
    "Все поддерживаемые (*.fst *.kicad_pcb *.dsn *.pcb *.PCB);;TopoR PCB (*.fst);;KiCad (*.kicad_pcb);;"
    "Specctra DSN (*.dsn);;P-CAD ASCII (*.pcb *.PCB);;Все файлы (*)");
const QString kSaveFilter = QObject::tr("TopoR PCB (*.fst);;KiCad (*.kicad_pcb);;P-CAD ASCII (*.pcb);;Specctra DSN (*.dsn)");
const QString kExportFilter = kSaveFilter + QObject::tr(";;Specctra SES (*.ses)");  // (a session is no design: the wiring alone)

}  // namespace

MainWindow::MainWindow()
    : doc_(new Document(this)), view_(new BoardView(doc_, this)), cmds_((initGuiResources(), new Commands(this))) {
  setDockOptions(AnimatedDocks | AllowNestedDocks | AllowTabbedDocks);
  // Bottom docks run under the side docks, as in TopoR.
  setCorner(Qt::BottomLeftCorner, Qt::BottomDockWidgetArea);
  setCorner(Qt::BottomRightCorner, Qt::BottomDockWidgetArea);

  bindCommands();
  // While a fragment is dragged or pasted the board holds it unfinished: only what turns it, drops it or changes the
  // view works, an edit or a file written would be of the unfinished board.
  cmds_->setGate([this](const QString& id) {
    if (!view_->isDragging()) return true;
    static const QStringList own{"Accel_Undo", "Accel_Cancel", "Accel_RotateLeft", "Accel_RotateRight", "Cmd_RotateAngle",
                                 "Accel_FlipHorizontally", "Accel_FlipVertically", "Accel_PrevView", "Accel_NextView", "Accel_Paste",
                                 "Cmd_Exit", "Cmd_CloseProject", "Accel_FileOpen", "Cmd_NewProject", "Cmd_ImportDesign", "Cmd_OpenExamples"};
    static const QStringList views{"Accel_Zoom", "Accel_Toggle", "Accel_Toogle", "Accel_View", "Accel_SetActiveLayer", "Accel_ColorScheme_",
                                   "Accel_VisibilityScheme_"};
    if (own.contains(id) || r::any_of(views, [&](const QString& v) { return id.startsWith(v); })) return true;
    showHint(tr("Закончите вставку или перетаскивание (Esc — отменить)"), 5000);
    return false;
  });
  buildMenus();
  buildToolbars();

  // Canvas with the vertical editor toolbars on its left.
  auto* central = new QWidget(this);
  auto* h = new QHBoxLayout(central);
  h->setContentsMargins(0, 0, 0, 0);
  h->setSpacing(0);
  auto* bars = new QVBoxLayout;
  bars->setContentsMargins(0, 0, 0, 0);
  bars->setSpacing(0);
  modeBar_ = new ModeBar(tr("Режимы Редактора"), "editor_mode_toolbar", cmds_,
                         {"Cmd_ModeSelect", "Accel_FM", "-", "Accel_RouteMode", "Cmd_ModeBoard", "Cmd_ModeKeepout",
                          "Cmd_ModeCopper", "Cmd_ModeDetail", "Accel_InsertText", "Cmd_ModeVia", "-",
                          "Cmd_ModeSwap", "Accel_Measure"},
                         central);
  autoBar_ = new ModeBar(tr("Действия Редактора Топологии"), "editor_autoproc_toolbar", cmds_,
                         {"Accel_RecalcWires", "Accel_RefineWires", "Accel_AutoStart", "-", "Cmd_Teardrops"}, central);
  bars->addWidget(modeBar_);
  bars->addSpacing(12);
  bars->addWidget(autoBar_);
  bars->addStretch(1);
  h->addLayout(bars);
  h->addWidget(view_, 1);
  setCentralWidget(central);

  buildDocks();
  buildStatusBar();
  defaultState_ = saveState();
  restoreLayout();
  cmds_->applyOverrides(AppSettings::shortcuts());

  connect(view_, &BoardView::status, this, [this](const QString& s) { showHint(s); });
  connect(view_, &BoardView::cursorMoved, this, &MainWindow::updateCursor);
  connect(view_, &BoardView::clicked, this, [this](Vec2 w) {
    origin_ = w;
    updateCursor(w);
  });
  connect(view_, &BoardView::modeChanged, this, &MainWindow::updateModeButtons);
  connect(view_, &BoardView::contextMenuRequested, this, &MainWindow::showContextMenu);
  connect(view_, &BoardView::measured, this, [this](const QString& t) { showHint(t, 0); });
  connect(doc_, &Document::selectionChanged, this, &MainWindow::describeSelection);
  connect(view_, &BoardView::routeAngleChanged, this, [this](RouteAngle a) {
    stAngle_->setText(a == RouteAngle::Deg45 ? "x45" : a == RouteAngle::Arc ? "Arc" : "Any");
    (*cmds_)["Accel_ToogleOrtho"]->setChecked(a == RouteAngle::Deg45);
  });
  connect(view_, &BoardView::viewChanged, this, [this] {
    (*cmds_)["Accel_ToggleNetlines"]->setChecked(view_->ratsnestVisible());
    (*cmds_)["Accel_ToggleActiveLayerOnly"]->setChecked(view_->onlyActiveLayer());
    bool snap = doc_->hasBoard() && doc_->display().alignToGrid;
    stGrid_->setText(snap ? "Grid:on" : "Grid:off");
    (*cmds_)["Accel_ToogleGrid"]->setChecked(snap);
  });
  connect(doc_, &Document::boardReplaced, this, [this] {
    cmds_->setBoardOpen(doc_->hasBoard());
    origin_.reset();
    updateTitle();
    updateStatus();
    updateCursor({});
  });
  connect(doc_, &Document::boardChanged, this, &MainWindow::updateStatus);
  // «Капельки» is the design's: the button shows what the board has (after an undo too).
  auto teardropsShown = [this] { (*cmds_)["Cmd_Teardrops"]->setChecked(doc_->hasBoard() && doc_->board()->settings.route.teardrops); };
  connect(doc_, &Document::boardChanged, this, teardropsShown);
  connect(doc_, &Document::boardReplaced, this, teardropsShown);
  connect(doc_, &Document::drcChanged, this, &MainWindow::updateStatus);
  connect(doc_, &Document::unitChanged, this, [this] {
    updateStatus();
    updateCursor(cursor_);
  });
  connect(doc_->undoStack(), &QUndoStack::cleanChanged, this, &MainWindow::updateTitle);
  (*cmds_)["Accel_ToggleNetlines"]->setChecked(view_->ratsnestVisible());
  updateModeButtons();
  updateTitle();
  updateStatus();
  applyMcpSettings();
}

// ---------------------------------------------------------------- the MCP server

mcp::Server* MainWindow::mcpServer() {
  if (!mcp_) {
    mcp_ = new mcp::Server(mcp::Tools::instructions(), this);
    new mcp::Tools(this, mcp_);
    connect(mcp_, &mcp::Server::called, this, [this](const QString& tool) { showHint(tr("MCP: %1").arg(tool), 3000); });
  }
  return mcp_;
}

bool MainWindow::startMcpHttp(quint16 port, QString* error) {
  if (!mcpHttp_) mcpHttp_ = new mcp::HttpTransport(mcpServer(), this);
  if (AppSettings::mcpTokenRequired()) {
    const QString token = AppSettings::mcpToken();
    if (token.isEmpty()) {  // (a server open to all is not what was asked for)
      const QString text = tr("MCP-сервер не запущен: не удалось записать токен в %1").arg(AppSettings::mcpTokenFile());
      doc_->addLog({LogMessage::Kind::Warning, tr("MCP-сервер"), text});
      showHint(text, 10000);
      if (error) *error = text;
      stopMcpHttp();
      return false;
    }
    mcpHttp_->setToken(token.toLatin1());
  } else {
    mcpHttp_->setToken({});
  }
  if (mcpHttp_->listening() && (port == 0 || mcpHttp_->port() == port)) return true;
  if (mcpHttp_->listen(port)) {
    doc_->addLog({LogMessage::Kind::Info, tr("MCP-сервер"), tr("MCP-сервер слушает %1").arg(mcpHttp_->url())});
    return true;
  }
  const QString text = tr("MCP-сервер не запущен: порт %1 — %2").arg(port).arg(mcpHttp_->error());
  doc_->addLog({LogMessage::Kind::Warning, tr("MCP-сервер"), text});
  showHint(text, 10000);
  if (error) *error = mcpHttp_->error();
  return false;
}

void MainWindow::stopMcpHttp() {
  if (!mcpHttp_) return;
  delete mcpHttp_;
  mcpHttp_ = nullptr;
}

QString MainWindow::mcpUrl() const { return mcpHttp_ && mcpHttp_->listening() ? mcpHttp_->url() : QString(); }

void MainWindow::startMcpStdio() {
  auto* io = new mcp::StdioTransport(mcpServer(), this);
  connect(io, &mcp::StdioTransport::closed, qApp, &QApplication::quit);
}

// The setting of «Настройки программы»: on, the server listens on its port; off, it stops (one started by `--mcp`
// for this run stays).
void MainWindow::applyMcpSettings() {
  if (AppSettings::mcpEnabled()) startMcpHttp(quint16(AppSettings::mcpPort()));
  else if (!mcpForRun_) stopMcpHttp();
}

// ---------------------------------------------------------------- commands

void MainWindow::bindCommands() {
  Commands& c = *cmds_;
  // Файл
  c.bind("Cmd_NewProject", [this] { newProject(); }, false);
  c.bind("Accel_FileOpen", [this] { open(); }, false);
  c.bind("Cmd_ImportDesign", [this] { importDesign(); }, false);
  c.bind("Cmd_OpenExamples", [this] { openExamples(); }, false);
  c.bind("Cmd_CloseProject", [this] { closeBoard(); }, false);
  c.bind("Accel_FileSave", [this] { save(); });
  c.bind("Cmd_SaveAs", [this] { saveAs(); });
  c.bind("Cmd_ImportSes", [this] { importSes(); });
  c.bind("Cmd_ExportDesign", [this] { exportDesign(); });
  c.bind("Cmd_ExportSvg", [this] { exportSvg(); });
  c.bind("Cmd_ExportBom", [this] { exportBom(); });
  c.bind("Cmd_Gerber", [this] { exportGerber(); });
  c.bind("Cmd_Drill", [this] { exportGerber(); });  // drill files are written with the Gerbers
  c.bind("Cmd_Exit", [this] { close(); }, false);

  // Правка
  // Undo during a drag or a paste only drops what is being dragged.
  auto* undo = c.bind("Accel_Undo", [this] { view_->isDragging() ? view_->cancelTool() : doc_->undoStack()->undo(); }, false);
  auto* redo = c.bind("Accel_Redo", [this] { if (!view_->isDragging()) doc_->undoStack()->redo(); }, false);
  undo->setEnabled(false);
  redo->setEnabled(false);
  connect(doc_->undoStack(), &QUndoStack::canUndoChanged, undo, &QAction::setEnabled);
  connect(doc_->undoStack(), &QUndoStack::canRedoChanged, redo, &QAction::setEnabled);
  c.bind("Accel_Delete", [this] { view_->deleteSelection(); });
  c.bind("Accel_Cut", [this] { view_->cutSelection(); });
  c.bind("Accel_Copy", [this] { view_->copySelection(); });
  c.bind("Accel_Paste", [this] { view_->paste(); });
  c.bind("Accel_Duplicate", [this] { view_->duplicateSelection(); });
  c.bind("Accel_SelAll", [this] { view_->selectAll(); });
  c.bind("Accel_Fix", [this] { view_->toggleFix(); });
  c.bind("Cmd_FlexFix", [this] { view_->toggleFlexFix(); });
  c.bind("Accel_Layer", [this] { view_->changeLayer(); });
  c.bind("Accel_Reduce", [this] { view_->straighten(); });
  c.bind("Accel_Unlink", [this] { view_->unlinkSelection(); });
  c.bind("Accel_ChangeNet", [this] { view_->changeNet(); });
  c.bind("Accel_SelInvert", [this] { view_->invertSelection(); });
  c.bind("Accel_FlipHorizontally", [this] { view_->flipSelection(false); });
  c.bind("Accel_FlipVertically", [this] { view_->flipSelection(true); });
  c.bind("Accel_Width", [this] { view_->changeTrackWidth(); });
  c.bind("Accel_ZipWire", [this] { view_->zipSelection(); });
  c.bind("Accel_UnZipWire", [this] { view_->unzipSelection(); });
  c.bind("Accel_Serpent", [this] { view_->serpentSelection(); });
  // «Создать змейки»: the signals the delay rules find short are made longer by serpents; the poured copper areas
  // of the layers the serpents stand on are poured anew round them.
  c.bind("Cmd_Serpents", [this] { createSerpents(); });
  // On a serpent the command is «Преобразовать в проводник» (TopoR's two entries of the context menu).
  auto nameSerpent = [this] {
    const bool serpent = view_->selectionIsSerpents();
    QAction* a = (*cmds_)["Accel_Serpent"];
    a->setText(serpent ? tr("П&реобразовать в проводник") : tr("П&реобразовать в змейку"));
    a->setToolTip(serpent ? tr("Преобразовать в проводник") : tr("Преобразовать в змейку"));
  };
  connect(doc_, &Document::selectionChanged, this, nameSerpent);
  connect(doc_, &Document::boardChanged, this, nameSerpent);  // (the same tracks, a serpent no more)
  c.bind("Accel_SwapZipNets", [this] { view_->swapZipNets(); });
  c.bind("Accel_Pour", [this] { pourSelected(0); });
  c.bind("Accel_UnPourWithRestore", [this] { pourSelected(1); });
  c.bind("Cmd_RePour", [this] { pourSelected(2); });
  c.bind("Accel_SelCyclic", [this] { view_->cycleSelection(); });
  c.bind("Accel_PrevView", [this] { view_->prevView(); });
  c.bind("Accel_NextView", [this] { view_->nextView(); });
  c.bind("Cmd_MeasureDots", [this] { view_->startMeasure(MeasureKind::Points); });
  c.bind("Cmd_MeasureObj", [this] { view_->startMeasure(MeasureKind::Objects); });
  c.bind("Accel_RotateLeft", [this] { view_->rotateSelection(90); });
  c.bind("Accel_RotateRight", [this] { view_->rotateSelection(-90); });
  c.bind("Cmd_RotateAngle", [this] {
    if (auto a = askRotationAngle(this)) view_->rotateSelection(*a);
  });

  // Вид
  c.bind("Accel_ZoomIn", [this] { view_->zoomBy(1.25); });
  c.bind("Accel_ZoomOut", [this] { view_->zoomBy(0.8); });
  c.bind("Accel_ZoomBoard", [this] { view_->fitBoard(); });
  c.bind("Accel_ZoomAll", [this] { view_->fitAll(); });
  c.bind("Accel_ZoomCenter", [this] { view_->centerAtCursor(); });
  c.bind("Accel_ToggleMetalLayers", [this] { view_->toggleMetalLayers(); });
  c.bind("Accel_ToggleNetlines", [this] { view_->setRatsnestVisible(!view_->ratsnestVisible()); });
  c.bind("Accel_ToggleActiveLayerOnly", [this] { view_->setOnlyActiveLayer(!view_->onlyActiveLayer()); });
  auto toggleShow = [this](const char* flag, bool def) {
    return [this, flag, def] {
      if (!doc_->hasBoard()) return;
      doc_->display().show[flag] = !doc_->display().flag(flag, def);
      doc_->displayChanged();
    };
  };
  c.bind("Accel_TogglePadDetails", toggleShow("showMetalPads", true));
  c.bind("Accel_ToggleWires", toggleShow("showWires", true));
  c.bind("Accel_ToggleThinWires", toggleShow("showThinWires", false));
  c.bind("Accel_ToggleCoppers", toggleShow("showCoppers", true));
  c.bind("Accel_ToggleKeepouts", toggleShow("showKeepouts", true));
  c.bind("Accel_ToggleGrid", [this] {
    doc_->display().gridShow = !doc_->display().gridShow;
    doc_->displayChanged();
  });
  c.bind("Accel_ToogleGrid", [this] {
    doc_->display().alignToGrid = !doc_->display().alignToGrid;
    doc_->displayChanged();
  });
  for (int i = 0; i < 20; ++i) {
    c.bind(QString("Accel_ColorScheme_%1").arg(i), [this, i] { display_->applyColorScheme(i); });
    c.bind(QString("Accel_VisibilityScheme_%1").arg(i), [this, i] { display_->applyViewScheme(i); });
  }

  // Дизайн
  c.bind("Accel_ShowDPE", [this] {
    DesignParamsDialog dlg(doc_, this);
    dlg.exec();
  });
  c.bind("Cmd_TextStyles", [this] {
    if (!doc_->hasBoard()) return;
    // The style of the selected text, if one is.
    int current = 0;
    for (ItemRef r : doc_->selectedItems())
      if (r.type == ItemType::Text) current = doc_->board()->texts[size_t(r.index)].style;
    TextStylesDialog dlg(*doc_->board(), doc_->unit(), current, this);
    connect(&dlg, &TextStylesDialog::applied, this, [this](const std::vector<TextStyle>& st, const std::vector<int>& origin) {
      auto before = doc_->beginEdit();
      setTextStyles(*doc_->board(), st, origin);
      doc_->commitEdit(before, tr("Изменить стили надписей"));
    });
    dlg.exec();
  });
  c.bind("Cmd_EditSettings", [this] { editLabelSettings(this, doc_); });
  c.bind("Cmd_PadConnect", [this] { editPadConnect(this, doc_); });
  c.bind("Cmd_MsgFilter", [this] { editMessageFilter(this, doc_); });
  c.bind("Cmd_Summary", [this] { showSummary(); });
  c.bind("Cmd_CopperArea", [this] { showCopperArea(this, doc_); });

  // Трассировка
  c.bind("Accel_TO", [this] { autoroute(); });
  c.bind("Accel_PT", [this] { autoplace(); });
  c.bind("Cmd_RouteWire", [this] {
    view_->setRoutePair(false);
    view_->setMode(Mode::Route);
  });
  c.bind("Cmd_RouteDiff", [this] {
    view_->setRoutePair(true);
    view_->setMode(Mode::Route);
  });
  c.bind("Cmd_Unroute", [this] { clearRouting(); });

  // Вставка
  c.bind("Accel_ViaSingle", [this] { view_->viaKey(); });

  // Инструменты
  c.bind("Accel_DRC", [this] { runDrc(); });
  c.bind("Cmd_WiresToCopper", [this] { WiresToCopperDialog::run(doc_, this); });
  // «Расставить фанауты»: vias beside the planar pads of BGAs and of the plane layers' nets (core/Fanouts.h); the
  // poured copper areas give way to them.
  c.bind("Cmd_Fanout", [this] { placeFanoutsNow(); });
  c.bind("Cmd_Eco", [this] { EcoDialog::run(doc_, this); });
  c.bind("Cmd_Teardrops", [this] { setTeardrops(!doc_->board()->settings.route.teardrops); });
  c.bind("Cmd_RestoreDiff", [this] { restoreDiffPairsNow(); });
  c.bind("Cmd_RemoveExcessVias", [this] { removeExcessViasNow(); });
  c.bind("Cmd_RemoveSinglePinNets", [this] { removeSinglePinNetsNow(); });
  c.bind("Accel_PourAllPoly", [this] { pour(true, false, tr("Залить все")); });
  c.bind("Accel_UnPourAllPoly", [this] { pour(false, true, tr("Удалить заливку у всех")); });
  c.bind("Accel_RePourAllPoly", [this] { pour(true, true, tr("Перезалить все")); });

  // Справка
  c.bind("Cmd_HotkeysHelp", [this] { showHotkeys(); }, false);
  c.bind("Cmd_Settings", [this] { showProgramSettings(); }, false);
  c.bind("Cmd_About", [this] { AboutDialog(this).exec(); }, false);

  // Режимы редактора и автопроцедуры
  c.bind("Cmd_ModeSelect", [this] { view_->setMode(Mode::Select); });
  // Вставка: shape tools of every target, texts.
  struct Target {
    const char* prefix;
    DrawTarget target;
  };
  struct Figure {
    const char* suffix;
    DrawShape shape;
  };
  for (auto [prefix, target] : {Target{"Board", DrawTarget::Board}, Target{"Keepout", DrawTarget::Keepout},
                                Target{"Copper", DrawTarget::Copper}, Target{"Detail", DrawTarget::Detail}})
    for (auto [suffix, shape] : {Figure{"Poly", DrawShape::Poly}, Figure{"Rect", DrawShape::Rect}, Figure{"Disk", DrawShape::Disk},
                                 Figure{"Circle", DrawShape::Circle}, Figure{"Line", DrawShape::Line},
                                 Figure{"ArcC", DrawShape::ArcC}, Figure{"ArcP", DrawShape::ArcP}}) {
      QString id = QString("Cmd_%1%2").arg(prefix, suffix);
      if (c.contains(id)) c.bind(id, [this, target, shape] { view_->startDraw(target, shape); });
    }
  c.bind("Accel_InsertText", [this] { view_->startText(); });
  c.bind("Cmd_ViaRow", [this] { view_->startVias(ViaKind::Row); });
  c.bind("Cmd_SwapPins", [this] { view_->startSwap(SwapKind::Pins); });
  c.bind("Cmd_SwapGates", [this] { view_->startSwap(SwapKind::Gates); });
  c.bind("Cmd_ViaMatrix", [this] { view_->startVias(ViaKind::Matrix); });
  c.bind("Cmd_FmNoPush", [this] { view_->startFreestyle(topo::Push::None); });
  c.bind("Cmd_FmPushVias", [this] { view_->startFreestyle(topo::Push::Vias); });
  c.bind("Cmd_FmPushComps", [this] { view_->startFreestyle(topo::Push::ViasAndComponents); });
  c.bind("Cmd_RecalcArcs", [this] { view_->recomputeShapes(); });
  c["Cmd_RecalcEdited"]->setChecked(QSettings().value("f5/editedOnly", true).toBool());
  c.bind("Cmd_RecalcEdited", [this] { QSettings().setValue("f5/editedOnly", (*cmds_)["Cmd_RecalcEdited"]->isChecked()); }, false);
  c["Cmd_RecalcModel"]->setChecked(QSettings().value("topo/model", true).toBool());
  c.bind("Cmd_RecalcModel", [this] { QSettings().setValue("topo/model", (*cmds_)["Cmd_RecalcModel"]->isChecked()); }, false);
  c.bind("Cmd_MoveVias", [this] { optimize(false); });
  c.bind("Cmd_MoveViasRefine", [this] { optimize(false, true); });
  c.bind("Cmd_RefineLayers", [this] { refine(true); });
  c.bind("Cmd_RefineSame", [this] { refine(false); });
  c.bind("Cmd_MoveCompsVias", [this] { optimize(true, true); });

  // Ручная прокладка, выделение, слои
  c.bind("Accel_Cancel", [this] { view_->cancelTool(); });
  c.bind("Accel_DelLast", [this] { view_->routeUndoLast(); });
  c.bind("Accel_Route2Target", [this] { view_->routeToTarget(); });
  c.bind("Accel_NavTarget", [this] { view_->nextTarget(); });
  c.bind("Accel_ToogleOrtho", [this] {
    view_->setRouteAngle(view_->routeAngle() == RouteAngle::Deg45 ? RouteAngle::Free : RouteAngle::Deg45);
  });
  for (int i = 0; i <= 9; ++i) c.bind(QString("Accel_SetActiveLayer%1").arg(i), [this, i] { view_->selectCopper(i); });
}

void MainWindow::buildMenus() {
  auto menu = [this](const QString& title, const QStringList& ids) {
    QMenu* m = menuBar()->addMenu(title);
    cmds_->fill(m, ids);
    return m;
  };
  auto sub = [this](QMenu* parent, const QString& title, const QStringList& ids) {
    QMenu* m = parent->addMenu(title);
    cmds_->fill(m, ids);
    return m;
  };
  auto shapeMenu = [&](QMenu* parent, const QString& title, const QString& p, bool disk, bool circle) {
    QMenu* m = parent->addMenu(title);
    cmds_->fill(m, {p + "Poly", p + "Rect"});
    if (disk) cmds_->fill(m, {p + "Disk"});
    if (circle) cmds_->fill(m, {p + "Circle"});
    cmds_->fill(m, {p + "Line"});
    sub(m, tr("&Дуга"), {p + "ArcC", p + "ArcP"});
  };

  QMenu* file = menu(tr("&Файл"), {"Cmd_NewProject", "Accel_FileOpen", "Cmd_OpenExamples", "Cmd_CloseProject", "-",
                                   "Accel_FileSave", "Cmd_SaveAs", "-", "Cmd_ImportDesign", "Cmd_ImportSes"});
  sub(file, tr("&Экспорт"), {"Cmd_ExportDesign", "-", "Cmd_ExportDxf", "Cmd_ExportSvg", "Cmd_ExportBom"});
  sub(file, tr("Файлы для п&роизводства"), {"Cmd_Gerber", "Cmd_Drill"});
  cmds_->fill(file, {"-", "Accel_Print", "-", "Cmd_Exit"});

  QMenu* edit = menu(tr("&Правка"), {"Accel_Undo", "Accel_Redo", "-", "Accel_Cut", "Accel_Copy", "Accel_Duplicate",
                                     "Accel_Paste", "Accel_Delete", "-", "Accel_SelAll", "Accel_SelInvert",
                                     "Accel_SelCyclic", "-", "Accel_Fix", "-", "Accel_Layer", "Accel_Width",
                                     "Accel_Reduce", "Accel_Serpent", "-", "Accel_Pour", "Accel_UnPourWithRestore",
                                     "Cmd_RePour", "-"});
  sub(edit, tr("Повер&нуть"), {"Accel_RotateLeft", "Accel_RotateRight", "Cmd_RotateAngle"});
  sub(edit, tr("Пере&вернуть"), {"Accel_FlipHorizontally", "Accel_FlipVertically"});
  cmds_->fill(edit, {"Accel_Unlink", "-", "Accel_ZipWire", "Accel_UnZipWire"});

  QMenu* view = menuBar()->addMenu(tr("&Вид"));
  sub(view, tr("П&анели"), {"Accel_ViewProject", "Accel_ViewOutput", "Accel_ViewSearch", "Accel_ViewDispCtrl",
                            "Accel_ViewPropertyBar"});
  cmds_->fill(view, {"-", "Accel_ZoomIn", "Accel_ZoomOut", "Accel_ZoomBoard", "Accel_ZoomAll", "Accel_ZoomCenter", "-",
                     "Accel_PrevView", "Accel_NextView"});

  menu(tr("&Дизайн"), {"Accel_ShowDPE", "Cmd_TextStyles", "Cmd_EditSettings", "Cmd_PadConnect", "Cmd_MsgFilter", "-",
                       "Cmd_CopperArea", "Cmd_Summary"});
  menu(tr("Т&рассировка"), {"Accel_TO", "-", "Accel_RouteMode", "Cmd_RouteDiff", "-", "Cmd_Unroute"});

  QMenu* insert = menuBar()->addMenu(tr("Вс&тавка"));
  shapeMenu(insert, tr("&Контур платы"), "Cmd_Board", false, true);
  shapeMenu(insert, tr("&Запрет"), "Cmd_Keepout", true, true);
  shapeMenu(insert, tr("Область &металлизации"), "Cmd_Copper", true, false);
  shapeMenu(insert, tr("&Деталь"), "Cmd_Detail", true, true);
  cmds_->fill(insert, {"Accel_InsertText"});
  sub(insert, tr("&Переход"), {"Accel_ViaSingle", "Cmd_ViaRow", "Cmd_ViaMatrix"});

  QMenu* tools = menu(tr("&Инструменты"), {"Accel_PT", "Accel_DRC", "-", "Cmd_SwapPins", "Cmd_SwapGates", "-",
                                           "Cmd_MeasureDots", "Cmd_MeasureObj", "-", "Cmd_RestoreDiff", "Cmd_Serpents",
                                           "-", "Cmd_Fanout", "Cmd_WiresToCopper"});
  sub(tools, tr("Области &металлизации"), {"Accel_PourAllPoly", "Accel_UnPourAllPoly", "Accel_RePourAllPoly"});
  cmds_->fill(tools, {"-", "Cmd_RemoveExcessVias", "Cmd_RemoveSinglePinNets", "-", "Cmd_Sync", "Cmd_Eco", "-",
                      "Cmd_RecalcEdited", "Cmd_RecalcModel", "Cmd_Settings"});

  menu(tr("&Справка"), {"Accel_Help", "Cmd_Features", "Cmd_HotkeysHelp", "-", "Cmd_HomePage", "-", "Cmd_About"});
}

void MainWindow::buildToolbars() {
  auto bar = [this](const QString& name, const QString& title, const QStringList& ids) {
    auto* tb = new QToolBar(title, this);
    tb->setObjectName(name);
    tb->setIconSize({20, 20});
    cmds_->fill(tb, ids);
    addToolBar(Qt::TopToolBarArea, tb);
    return tb;
  };
  bar("ide_toolbar", tr("Стандартная"),
      {"Cmd_Settings", "Cmd_NewProject", "Cmd_ImportDesign", "Accel_FileOpen", "Accel_FileSave", "-", "Accel_ShowDPE",
       "-", "Cmd_ExportDesign"});
  bar("pcbdoctb_edit2", tr("Инструменты"),
      {"Accel_Fix", "Accel_Delete", "Accel_Width", "Accel_Reduce", "Accel_Serpent", "-", "Accel_ZipWire",
       "Accel_UnZipWire", "-", "Cmd_FlexFix"});
  bar("pcbdoctb_mode", tr("Режимы"), {"Accel_PT", "Accel_TO", "-", "Accel_DRC"});
  bar("pcbdoctb_view", tr("Вид"), {"Accel_PrevView", "Accel_NextView", "Accel_ZoomAll", "Accel_ZoomBoard"});
  bar("pcbdoctb_edit", tr("Правка"), {"Accel_Cut", "Accel_Copy", "Accel_Paste", "-", "Accel_Undo", "Accel_Redo"});
}

QDockWidget* MainWindow::addDock(const QString& objectName, const QString& title, QWidget* w, Qt::DockWidgetArea area,
                                 const QString& toggleCommand) {
  auto* d = new QDockWidget(title, this);
  d->setObjectName(objectName);
  d->setWidget(w);
  addDockWidget(area, d);
  // The «Вид › Панели» command shows/hides the dock and follows its visibility.
  QAction* a = (*cmds_)[toggleCommand];
  a->setCheckable(true);
  a->setChecked(true);
  cmds_->bind(toggleCommand, [d] { d->setVisible(!d->isVisible()); }, false);
  connect(d, &QDockWidget::visibilityChanged, a, [a, d] { a->setChecked(!d->isHidden()); });
  return d;
}

void MainWindow::buildDocks() {
  projectPanel_ = new ProjectPanel(doc_, this);
  recovery_ = new Recovery(doc_, this);
  recovery_->setBusy([this] { return view_->isDragging(); });
  connect(projectPanel_, &ProjectPanel::openRequested, this, [this](const QString& p) {
    if (maybeSave()) openFile(p);
  });
  connect(projectPanel_, &ProjectPanel::projectEdited, this, &MainWindow::saveProject);
  connect(projectPanel_, &ProjectPanel::copyProjectRequested, this, &MainWindow::copyProject);
  auto* projectDock = addDock("Project_View", tr("Проект"), projectPanel_, Qt::LeftDockWidgetArea, "Accel_ViewProject");
  auto* search = new SearchPanel(doc_, view_, this);
  auto* searchDock = addDock("Search_View", tr("Поиск"), search, Qt::LeftDockWidgetArea, "Accel_ViewSearch");
  // Ctrl+F also puts the cursor into the search field when the panel is shown.
  connect((*cmds_)["Accel_ViewSearch"], &QAction::triggered, search, [search, searchDock] {
    if (searchDock->isVisible()) search->focusSearch();
  });
  splitDockWidget(projectDock, searchDock, Qt::Vertical);
  auto* propsPanel = new PropertiesPanel(doc_, this);
  connect(propsPanel, &PropertiesPanel::status, this, [this](const QString& s) { showHint(s); });
  auto* props = addDock("properties", tr("Свойства"), propsPanel, Qt::BottomDockWidgetArea,
                        "Accel_ViewPropertyBar");
  auto* messages = new MessagesPanel(doc_, view_, this);
  connect(messages, &MessagesPanel::drcSettingsRequested, this, &MainWindow::runDrc);
  auto* output = addDock("Output_View", tr("Окно сообщений"), messages, Qt::BottomDockWidgetArea, "Accel_ViewOutput");
  splitDockWidget(props, output, Qt::Horizontal);
  display_ = new DisplayPanel(doc_, this);
  auto* display = addDock("display_control", tr("Управление отображением"), display_, Qt::RightDockWidgetArea,
                          "Accel_ViewDispCtrl");
  // TopoR default sizes.
  resizeDocks({projectDock, display}, {229, 227}, Qt::Horizontal);
  resizeDocks({props}, {146}, Qt::Vertical);
  resizeDocks({projectDock, searchDock}, {688, 310}, Qt::Vertical);
  resizeDocks({props, output}, {476, 524}, Qt::Horizontal);
}

void MainWindow::buildStatusBar() {
  auto field = [this](int minWidth) {
    auto* l = new QLabel(this);
    l->setFrameShape(QFrame::StyledPanel);
    l->setMinimumWidth(minWidth);
    return l;
  };
  stMain_ = field(260);
  stHint_ = field(100);
  stXY_ = field(260);
  stGrid_ = field(50);
  stAngle_ = field(32);
  stGrid_->setText("Grid:off");
  stAngle_->setText("Any");
  stAngle_->setToolTip(tr("Привязка к углу: Any — любой, x45 — кратный 45° (O)"));
  statusBar()->addWidget(stMain_);
  statusBar()->addWidget(stHint_, 1);
  statusBar()->addPermanentWidget(stXY_);
  statusBar()->addPermanentWidget(stGrid_);
  statusBar()->addPermanentWidget(stAngle_);
  updateCursor({});
}

void MainWindow::restoreLayout() {
  QByteArray geom = AppSettings::windowGeometry();
  if (!geom.isEmpty()) restoreGeometry(geom);
  else resize(1400, 900);
  QByteArray state = AppSettings::windowState();
  if (!state.isEmpty()) restoreState(state);
}

void MainWindow::showProgramSettings() {
  ProgramSettingsDialog dlg(cmds_, this);
  connect(&dlg, &ProgramSettingsDialog::importToporRequested, this, [this](const QString& cfg) { importToporSettings(cfg); });
  connect(&dlg, &ProgramSettingsDialog::resetRequested, this, &MainWindow::resetSettings);
  dlg.exec();
  applyMcpSettings();
}

void MainWindow::resetSettings() {
  QSettings().clear();
  AppSettings::setToporImported();  // a reset must not bring TopoR's settings back by itself
  cmds_->resetShortcuts();
  restoreState(defaultState_);
  projectPanel_->refreshHistory();
  showHint(tr("Настройки программы сброшены"));
}

bool MainWindow::importToporSettings(const QString& cfg, bool interactive) {
  QString error;
  auto t = readToporConfig(cfg, &error);
  if (!t) {
    if (interactive) QMessageBox::warning(this, tr("Настройки TopoR"), error);
    return false;
  }
  int keys = 0;
  for (auto it = t->accelerators.cbegin(); it != t->accelerators.cend(); ++it)
    if (cmds_->contains(it.key())) {
      cmds_->setShortcuts(it.key(), it.value());
      ++keys;
    }
  AppSettings::setShortcuts(cmds_->overrides());
  applyToporLayout(*t);
  AppSettings::mergeRecentFiles(t->recentProjects);
  projectPanel_->refreshHistory();
  if (t->openLastProject) AppSettings::setOpenLastProject(*t->openLastProject);
  AppSettings::setToporImported();
  doc_->addLog({LogMessage::Kind::Info, tr("Настройки"),
                tr("Импортированы настройки TopoR (%1): горячих клавиш %2, панелей %3, недавних проектов %4")
                    .arg(QDir::toNativeSeparators(cfg))
                    .arg(keys)
                    .arg(t->panels.size())
                    .arg(t->recentProjects.size())});
  showHint(tr("Импортированы настройки TopoR"));
  return true;
}

void MainWindow::applyToporLayout(const ToporSettings& t) {
  auto area = [](const QString& s) {
    if (s == "left") return Qt::LeftDockWidgetArea;
    if (s == "right") return Qt::RightDockWidgetArea;
    if (s == "top") return Qt::TopDockWidgetArea;
    return Qt::BottomDockWidgetArea;
  };
  // Docks: per side in TopoR's order, split along the side, with TopoR's sizes.
  std::map<QString, std::vector<const ToporPanel*>> sides;
  for (auto& p : t.panels)
    if (auto* d = findChild<QDockWidget*>(p.name)) {
      if (p.state == "float") {
        d->setFloating(true);
        continue;
      }
      d->setFloating(false);
      sides[p.state].push_back(&p);
    }
  for (auto& [state, list] : sides) {
    bool vertical = state == "left" || state == "right";
    r::sort(list, {}, [&](const ToporPanel* p) { return vertical ? p->posVert : p->posHor; });
    QList<QDockWidget*> docks;
    QList<int> share;
    for (auto* p : list) {
      auto* d = findChild<QDockWidget*>(p->name);
      if (docks.isEmpty()) addDockWidget(area(state), d);
      else splitDockWidget(docks.back(), d, vertical ? Qt::Vertical : Qt::Horizontal);
      d->setVisible(p->visible);
      docks << d;
      share << std::max(1, int(p->spaceScale * 1000));
    }
    const ToporPanel* first = list.front();
    resizeDocks({docks.front()}, {vertical ? first->widthDocked : first->heightDocked}, vertical ? Qt::Horizontal : Qt::Vertical);
    if (docks.size() > 1) resizeDocks(docks, share, vertical ? Qt::Vertical : Qt::Horizontal);
  }
  // Toolbars of the window (the editor's mode bars stay beside the canvas).
  std::vector<const ToporPanel*> bars;
  for (auto& p : t.panels)
    if (auto* tb = findChild<QToolBar*>(p.name); tb && tb->parentWidget() == this) bars.push_back(&p);
  r::sort(bars, {}, [](const ToporPanel* p) { return std::pair{p->posVert, p->posHor}; });
  for (auto* p : bars) {
    auto* tb = findChild<QToolBar*>(p->name);
    Qt::ToolBarArea a = p->state == "left" ? Qt::LeftToolBarArea : p->state == "right" ? Qt::RightToolBarArea
                        : p->state == "bottom" ? Qt::BottomToolBarArea : Qt::TopToolBarArea;
    addToolBar(a, tb);
  }
}

bool MainWindow::event(QEvent* e) {
  // Status tips go to the hint field, as TopoR shows them, not over the whole bar.
  if (e->type() == QEvent::StatusTip) {
    QString tip = static_cast<QStatusTipEvent*>(e)->tip();
    stHint_->setText(tip.isEmpty() ? hint_ : tip);
    return true;
  }
  return QMainWindow::event(e);
}

void MainWindow::closeEvent(QCloseEvent* e) {
  if (!maybeSave()) {
    e->ignore();
    return;
  }
  AppSettings::setWindowLayout(saveGeometry(), saveState());
  AppSettings::setShortcuts(cmds_->overrides());
  stopProcedure();
  e->accept();
}

MainWindow::~MainWindow() {
  stopProcedure();  // (stdin's end quits without closing the window)
  // The document goes with the window's children, after the window itself: what it says then is for nobody.
  doc_->disconnect(this);
  doc_->undoStack()->disconnect(this);
}

// ---------------------------------------------------------------- procedures in the background

bool MainWindow::beginProcedure(const QString& title, std::shared_ptr<std::atomic<bool>> cancel) {
  if (!doc_->hasBoard()) return false;
  if (proc_) {
    showHint(tr("Выполняется «%1»: дождитесь её окончания").arg(proc_->title), 5000);
    return false;
  }
  proc_ = Procedure{title, std::move(cancel)};
  return true;
}

void MainWindow::procedureRuns(QFutureWatcherBase* watcher) {
  proc_->watcher = watcher;
  proc_->revision = doc_->revision();  // (the board as the copy was taken, its model built)
}

bool MainWindow::endProcedure() {
  if (!proc_) return false;
  const Procedure p = std::move(*proc_);
  proc_.reset();
  if (closing_) return false;
  if (doc_->hasBoard() && doc_->revision() == p.revision) return true;
  const QString text = tr("результат не применён: плата изменилась, пока процедура выполнялась");
  doc_->addLog({LogMessage::Kind::Warning, p.title, text});
  showHint(p.title + ": " + text, 10000);
  emit procedureFinished(p.title, text, false);
  return false;
}

void MainWindow::stopProcedure() {
  if (!proc_) return;
  closing_ = true;
  if (proc_->cancel) proc_->cancel->store(true);
  // Its thread must be done before the program's objects go (the pool would wait for it after the window is gone).
  if (proc_->watcher) proc_->watcher->waitForFinished();
}

QString MainWindow::busy() const {
  if (proc_) return QString("«%1» is running (job waits for it)").arg(proc_->title);
  if (const QWidget* m = QApplication::activeModalWidget()) return QString("a dialog is open in the editor: «%1»").arg(m->windowTitle());
  if (QApplication::activePopupWidget()) return "a menu is open in the editor";
  if (view_->isDragging() || view_->isRouting()) return "the user is dragging or routing in the editor";
  return {};
}

// ---------------------------------------------------------------- status bar

// The one-shot procedures of «Инструменты», as their commands do them — one step of undo, the pours anew where the
// copper changed, the outcome in the hint and the window of messages — with their results for the MCP tools.

std::optional<AutoSerpents> MainWindow::createSerpents() {
  Board& b = *doc_->board();
  const QString group = tr("Создание змеек");
  doc_->clearLog(group);
  if (b.hispeed.delays.empty() && r::none_of(b.hispeed.diffSignals, [](const DiffSignal& d) { return d.mismatch > 0; })) {
    showHint(tr("Правила выравнивания задержек не заданы"));
    return std::nullopt;
  }
  auto before = doc_->beginEdit();
  const AutoSerpents r = autoSerpents(b);
  if (!r.made && !r.raised) {
    const QString said = r.left ? tr("Змейки не созданы: для выравнивания нет места. Не выполнено правил: %1").arg(r.left)
                                : tr("Проводники, нуждающиеся в выравнивании, не обнаружены");
    if (r.left) doc_->addLog({LogMessage::Kind::Warning, group, said});
    showHint(said);
    return r;
  }
  // The pours of the layers with new or longer serpents give way to them.
  std::set<LayerId> layers;
  for (const Track& t : b.tracks)
    if (t.serp >= 0 && t.zip < 0) layers.insert(t.layer);
  ZoneFillOptions pour;
  for (int z = 0; z < int(b.zones.size()); ++z)
    if (!b.zones[size_t(z)].filled.empty() && !b.zones[size_t(z)].alwaysCopper() && layers.contains(b.zones[size_t(z)].layer)) pour.only.push_back(z);
  if (!pour.only.empty()) fillZones(b, pour);
  doc_->clearSelection();
  doc_->invalidateModel();
  doc_->commitEdit(before, tr("Создать змейки"), false);
  const QString said = tr("Создано змеек: %1, удлинено: %2. Не выполнено правил выравнивания: %3").arg(r.made).arg(r.raised).arg(r.left);
  doc_->addLog({r.left ? LogMessage::Kind::Warning : LogMessage::Kind::Info, group, said});
  showHint(said);
  return r;
}

FanoutResult MainWindow::placeFanoutsNow() {
  Board& b = *doc_->board();
  const QString group = tr("Расстановка фанаутов");
  doc_->clearLog(group);
  auto before = doc_->beginEdit();
  const FanoutResult r = placeFanouts(b);
  auto told = [&] {
    for (int pi : r.blocked) {
      const Pad& p = b.pads[size_t(pi)];
      const QString name = (p.component >= 0 ? QString::fromStdString(b.components[size_t(p.component)].ref) + "-" : QString()) + QString::fromStdString(p.number);
      doc_->addLog({LogMessage::Kind::Warning, group,
                    tr("Контакт %1 (цепь '%2', %3; %4 мм): для перехода нет места")
                        .arg(name, p.net >= 0 ? QString::fromStdString(b.nets[size_t(p.net)].name) : QString(),
                             QString::number(double(p.pos.x) / kNmPerMm, 'f', 3), QString::number(-double(p.pos.y) / kNmPerMm, 'f', 3))});
    }
  };
  if (!r.vias && !r.pads) {
    told();
    showHint(r.blocked.empty() ? tr("Контактов, которым нужны фанауты, не обнаружено")
                               : tr("Фанауты не расставлены: нет места. Контактов без перехода: %1").arg(r.blocked.size()));
    return r;
  }
  ZoneFillOptions pour;
  for (int z = 0; z < int(b.zones.size()); ++z)
    if (!b.zones[size_t(z)].filled.empty() && !b.zones[size_t(z)].alwaysCopper()) pour.only.push_back(z);
  if (!pour.only.empty()) fillZones(b, pour);
  doc_->clearSelection();
  doc_->invalidateModel();
  doc_->commitEdit(before, tr("Расставить фанауты"), false);
  const QString said = tr("Расставлено фанаутов: %1, подключено контактов: %2, компонентов BGA: %3. Контактов без перехода: %4")
                           .arg(r.vias)
                           .arg(r.pads)
                           .arg(r.components)
                           .arg(r.blocked.size());
  doc_->addLog({r.blocked.empty() ? LogMessage::Kind::Info : LogMessage::Kind::Warning, group, said});
  told();
  showHint(said);
  return r;
}

int MainWindow::setTeardrops(bool on) {
  RouteSettings& rs = doc_->board()->settings.route;
  if (rs.teardrops != on) {
    auto before = doc_->beginEdit();
    rs.teardrops = on;
    doc_->commitEdit(before, tr("Капельки"), false);
  }
  const int n = rs.teardrops ? int(doc_->teardrops().size()) : 0;
  showHint(rs.teardrops ? tr("Капельки включены: %1").arg(n) : tr("Капельки выключены"), 4000);
  return n;
}

RestoreResult MainWindow::restoreDiffPairsNow() {
  if (doc_->board()->hispeed.diffSignals.empty()) {
    showHint(tr("Нет заданных дифф. сигналов"));
    return {};
  }
  auto before = doc_->beginEdit();
  const RestoreResult r = restoreDiffPairs(*doc_->board());
  if (!r.sections) {
    showHint(tr("Дифф. пар, подходящих для восстановления, не обнаружено"));
    return r;
  }
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Восстановить дифф. пары проводников"), false);
  showHint(tr("Обнаружены и застёгнуты дифф. пары проводников для %1 дифф. сигналов").arg(r.pairs));
  return r;
}

int MainWindow::removeExcessViasNow() {
  auto before = doc_->beginEdit();
  int n = edit::removeExcessVias(*doc_->board());
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Удалить избыточные переходы"));
  showHint(tr("Удалено избыточных переходов: %1").arg(n));
  return n;
}

edit::SinglePinNets MainWindow::removeSinglePinNetsNow() {
  const QString group = tr("Удаление одноконтактных цепей");
  auto before = doc_->beginEdit();
  const edit::SinglePinNets r = edit::removeSinglePinNets(*doc_->board());
  doc_->clearLog(group);
  for (const std::string& name : r.skipped)
    doc_->addLog({LogMessage::Kind::Info, group,
                  tr("Цепь %1 оставлена: у неё есть проводники, переходы, области металлизации или через неё идёт сигнал")
                      .arg(QString::fromStdString(name))});
  if (!r.removed) {
    showHint(tr("Одноконтактные цепи не обнаружены."));
    return r;
  }
  doc_->clearSelection();
  doc_->invalidateModel();  // (the nets are numbered anew)
  doc_->commitEdit(before, tr("Удалить одноконтактные цепи"), false);
  doc_->addLog({LogMessage::Kind::Info, group, tr("Выполнено успешно. Удалено %1 цепей.").arg(r.removed)});
  showHint(tr("Выполнено успешно. Удалено %1 цепей.").arg(r.removed));
  return r;
}

void MainWindow::showHint(const QString& text, int ms) {
  lastHint_ = text;
  stHint_->setText(text);
  if (ms > 0)
    QTimer::singleShot(ms, stHint_, [this, text] {
      if (stHint_->text() == text) stHint_->setText(hint_);
    });
  else hint_ = text;
}

void MainWindow::updateStatus() {
  if (!doc_->hasBoard()) {
    stMain_->setText(tr("Нет открытого документа"));
    return;
  }
  const Board& b = *doc_->board();
  Unit u = doc_->unit();
  stMain_->setText(tr("Редактор топологии: %1 %2, переходов: %3, нарушений: %4")
                       .arg(formatLength(b.tracksLength(), u, 1))
                       .arg(unitName(u))
                       .arg(b.vias.size())
                       .arg(doc_->drc().size()));
}

void MainWindow::updateCursor(Vec2 w) {
  cursor_ = w;
  Unit u = doc_->unit();
  // TopoR shows coordinates with Y up; the model is Y down.
  QString s = QString("xy: %1/%2").arg(formatLength(w.x, u, 1), formatLength(-w.y, u, 1));
  if (origin_) {
    Vec2 d = w - *origin_;
    s += QString("    dxdy: %1/%2").arg(formatLength(d.x, u, 1), formatLength(-d.y, u, 1));
  }
  stXY_->setText(s + " " + unitName(u));
}

void MainWindow::updateModeButtons() {
  switch (view_->mode()) {
    case Mode::Select: modeBar_->setActiveMode("Cmd_ModeSelect"); break;
    case Mode::Freestyle: modeBar_->setActiveMode("Accel_FM"); break;
    case Mode::Draw: {
      static const char* groups[] = {"Cmd_ModeBoard", "Cmd_ModeKeepout", "Cmd_ModeCopper", "Cmd_ModeDetail"};
      modeBar_->setActiveMode(groups[int(view_->drawTarget())]);
      break;
    }
    case Mode::Text: modeBar_->setActiveMode("Accel_InsertText"); break;
    case Mode::Route: modeBar_->setActiveMode("Accel_RouteMode"); break;
    case Mode::Via: modeBar_->setActiveMode("Cmd_ModeVia"); break;
    case Mode::Measure: modeBar_->setActiveMode("Accel_Measure"); break;
    case Mode::Swap: modeBar_->setActiveMode("Cmd_ModeSwap"); break;
  }
}

void MainWindow::updateTitle() {
  // As TopoR: «TopoR - [Редактор ПП - file]».
  QString t = "XrTopoR";
  if (doc_->hasBoard())
    t = tr("%1 - [Редактор ПП - %2%3]")
            .arg(t, QFileInfo(doc_->path()).fileName(), doc_->undoStack()->isClean() ? "" : " *");
  else if (project_)
    t = QString("%1 - [%2]").arg(t, project_->name());
  setWindowTitle(t);
}

// ---------------------------------------------------------------- files

bool MainWindow::maybeSave() {
  if (autoplace_) autoplace_->finishNow();  // (what it has found is on the board, as one edit)
  if (view_->isDragging()) view_->cancelTool();  // (as undo: what is being dragged or pasted is dropped)
  if (!doc_->hasBoard() || doc_->undoStack()->isClean()) return true;
  auto r = QMessageBox::question(this, tr("Сохранение"),
                                 tr("Сохранить изменения в «%1»?").arg(QFileInfo(doc_->path()).fileName()),
                                 QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
  if (r == QMessageBox::Cancel) return false;
  return r == QMessageBox::Discard || save();
}

// A failure the user is told of in a message box — or, while the MCP server's tool works (quietError_), the
// tool's answer: a modal box would hold the call until someone closes it.
void MainWindow::warn(const QString& title, const QString& text) {
  if (quietError_) *quietError_ = text;
  else QMessageBox::warning(this, title, text);
}

void MainWindow::checkForUpdates() {
  if (!AppSettings::checkUpdates()) return;
  auto* check = new UpdateCheck(this);
  connect(check, &UpdateCheck::finished, this, [this, check](const UpdateCheck::Result& r) {
    check->deleteLater();
    if (!r.newer || r.tag == AppSettings::announcedRelease()) return;  // a failed check says nothing at start-up
    AppSettings::setAnnouncedRelease(r.tag);
    // Not modal: whatever started with the program (an MCP client, a procedure) goes on.
    auto* box = new QMessageBox(QMessageBox::Information, tr("Новая версия"),
                                tr("Вышла XrTopoR %1 (у вас %2).<br><br><a href=\"%3\">Страница выпуска</a> · "
                                   "<a href=\"%4\">Все выпуски</a>")
                                    .arg(r.tag.toHtmlEscaped(), QStringLiteral(XR_VERSION_FULL), r.url, releasesUrl()),
                                QMessageBox::Close, this);
    box->setTextFormat(Qt::RichText);
    box->setTextInteractionFlags(Qt::TextBrowserInteraction);
    box->setInformativeText(tr("Проверку при запуске можно выключить в «Справка › О программе»."));
    QPushButton* open = box->addButton(tr("Открыть страницу"), QMessageBox::AcceptRole);
    connect(open, &QPushButton::clicked, this, [url = r.url] { QDesktopServices::openUrl(QUrl(url)); });
    box->setAttribute(Qt::WA_DeleteOnClose);
    // show(), not open(): open() makes the box modal to the main window.
    box->setModal(false);
    box->show();
  });
  check->start();
}

bool MainWindow::openFile(const QString& path) {
  QFileInfo fi(path);
  if (fi.suffix().compare("fsproj", Qt::CaseInsensitive) == 0) return openProject(fi.absoluteFilePath());
  QString file = openableFile(fi.absoluteFilePath());
  if (file.isEmpty()) {
    warn(tr("Открыть"),
                         fi.suffix().compare("fsx", Qt::CaseInsensitive) == 0
                             ? tr("Формат TopoR .fsx не поддерживается: сохраните дизайн в TopoR как .fst "
                                  "(Файл › Экспорт › Экспорт дизайна) рядом с «%1».")
                                   .arg(fi.fileName())
                             : tr("Не удалось открыть «%1»: формат не поддерживается.").arg(fi.fileName()));
    return false;
  }
  const std::optional<Project> was = project_;
  // A design of the open project stays in it; otherwise a project next to it that lists it is opened.
  if (!project_ || !project_->contains(file)) {
    project_.reset();
    for (const QFileInfo& pf : QDir(fi.absolutePath()).entryInfoList({"*.fsproj"}, QDir::Files)) {
      auto p = Project::load(pf.absoluteFilePath(), nullptr);
      if (p && (p->contains(file) || p->contains(fi.absoluteFilePath()))) {
        project_ = std::move(*p);
        break;
      }
    }
    // None lists it: the design's own project, «<name>.fsproj» next to it — the one there, else a new one,
    // written when it is first edited (a file added, a folder made, «Сохранить как»).
    if (!project_) {
      QString own = fi.absolutePath() + "/" + fi.completeBaseName() + ".fsproj";
      if (!QFileInfo::exists(own)) project_ = Project::create(own);
      else if (auto p = Project::load(own, nullptr)) project_ = std::move(*p);
      if (project_) project_->add(fi.absoluteFilePath());
    }
    projectPanel_->setProject(project());
  }
  if (!openDesign(file)) {
    project_ = was;  // as if nothing was asked for: the design open stays, its project too
    projectPanel_->setProject(project());
    return false;
  }
  AppSettings::addRecentFile(project_ && project_->onDisk() ? project_->path() : file);
  projectPanel_->refreshHistory();
  return true;
}

bool MainWindow::openDesign(const QString& file) {
  // TopoR's «Восстановление данных»: a copy of unsaved work a crash left, newer than the file, is offered instead.
  // (Not to an MCP client: the copy is set aside for the user as the design is opened.)
  QString from = file, copied;
  openCancelled_ = false;
  while (!quietError_) {
    const QString copy = recovery_->leftOver(file);
    if (copy.isEmpty()) break;
    copied = QLocale().toString(QFileInfo(copy).lastModified(), QLocale::ShortFormat);
    const auto answer = QMessageBox::question(
        this, tr("Восстановление данных"),
        tr("Работа над «%1» не была сохранена: программа завершилась аварийно. Есть копия, сохранённая автоматически "
           "%2.\n\nВосстановить её?\n\n«Нет» — открыть файл, копия будет удалена.\n«Отмена» — не открывать, копия останется.")
            .arg(QFileInfo(file).fileName(), copied),
        QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel, QMessageBox::Yes);
    if (answer == QMessageBox::Yes) {
      from = copy;
      recovery_->take(copy);
      break;
    }
    if (answer != QMessageBox::No) {  // (Esc, the box closed)
      recovery_->letGo();
      openCancelled_ = true;
      return false;
    }
    if (!recovery_->drop(copy)) break;
  }
  auto r = io::loadBoard(from.toStdString());
  if (!r) {
    recovery_->letGo();
    warn(tr("Открыть"), QString::fromStdString(r.error()));
    return false;
  }
  // A design with no model of its own that still fits (from another system; a file whose routing was written
  // twice): its model will be built from the tracks, and the tracks lying exactly on another are junk there.
  topo::Topology::assignIds(**r);
  auto model = topo::loadTopology(**r, topo::sidecarPath(from.toStdString()));
  if (!model) (*r)->junkRemoved.twins += edit::removeJunkTracks(**r).twins;
  const bool recovered = from != file;
  if (recovered && (*r)->source) (*r)->source->path = QFileInfo(file).absoluteFilePath().toStdString();
  doc_->setBoard(std::move(*r), QFileInfo(file).absoluteFilePath());
  if (recovered) {
    // The file's own model is of the file: the copy's is taken.
    if (model) doc_->setTopology(std::make_unique<topo::Topology>(std::move(*model)));
    doc_->undoStack()->resetClean();  // unsaved until saved
    doc_->addLog({LogMessage::Kind::Warning, tr("Документ"),
                  tr("Восстановлена копия от %1: сохраните дизайн, чтобы записать её в файл.").arg(copied)});
  }
  showHint(tr("Открыт %1").arg(file));
  const Board& b = *doc_->board();
  doc_->addLog({LogMessage::Kind::Info, tr("Документ"),
                tr("Открыт %1: компонентов %2, цепей %3, проводников %4, переходов %5")
                    .arg(QFileInfo(file).fileName(), QString::number(b.components.size()), QString::number(b.nets.size()),
                         QString::number(b.tracks.size()), QString::number(b.vias.size()))});
  if (!b.designMeta.path.empty())
    doc_->addLog(b.designMeta.error.empty()
                     ? LogMessage{LogMessage::Kind::Info, tr("Документ"),
                                  tr("Правила и сигналы дизайна прочитаны из %1").arg(QFileInfo(QString::fromStdString(b.designMeta.path)).fileName())}
                     : LogMessage{LogMessage::Kind::Warning, tr("Документ"),
                                  tr("Не прочитан %1 (правила и сигналы дизайна): %2. При сохранении дизайна он останется рядом как .bak.")
                                      .arg(QFileInfo(QString::fromStdString(b.designMeta.path)).fileName(), QString::fromStdString(b.designMeta.error))});
  if (b.junkRemoved.netless > 0)
    doc_->addLog({LogMessage::Kind::Warning, tr("Документ"),
                  tr("Удалено дорожек без цепи: %1. Сохраните дизайн, чтобы убрать их из файла.").arg(b.junkRemoved.netless)});
  if (b.junkRemoved.twins + b.junkRemoved.crumbs > 0)
    doc_->addLog({LogMessage::Kind::Warning, tr("Документ"),
                  tr("Удалён мусор: совпадающих дорожек %1, хвостиков короче 5 мкм со свободным концом %2. Сохраните дизайн, чтобы убрать их из файла.")
                      .arg(b.junkRemoved.twins)
                      .arg(b.junkRemoved.crumbs)});
  if (project_) {
    project_->setOpened(doc_->path());
    if (project_->onDisk()) saveProject();
  }
  projectPanel_->refresh();
  updateTitle();
  return true;
}

bool MainWindow::openProject(const QString& path) {
  QString error;
  auto p = Project::load(path, &error);
  if (!p) {
    warn(tr("Открыть проект"), error);
    return false;
  }
  doc_->setBoard(nullptr, {});
  project_ = std::move(*p);
  projectPanel_->setProject(project());
  AppSettings::addRecentFile(project_->path());
  projectPanel_->refreshHistory();
  // The document open last time, else the first one the editor can open.
  QString doc = project_->openedDocument();
  if (doc.isEmpty() && !project_->documents().isEmpty()) doc = project_->documents().front();
  if (!doc.isEmpty()) openDesign(doc);
  else showHint(tr("В проекте нет документов, которые можно открыть (формат .fsx не поддерживается)"), 10000);
  updateTitle();
  return true;
}

void MainWindow::saveProject() {
  if (!project_) return;
  QString error;
  if (!project_->save(&error)) showHint(tr("Не удалось сохранить проект: %1").arg(error), 10000);
}

void MainWindow::newProject() {
  if (!maybeSave()) return;
  QString start = doc_->hasBoard() ? QFileInfo(doc_->path()).absolutePath() + "/" + QFileInfo(doc_->path()).completeBaseName()
                                   : QDir::homePath();
  QString f = QFileDialog::getSaveFileName(this, tr("Создать проект"), start + ".fsproj", tr("Проект TopoR (*.fsproj)"));
  if (f.isEmpty()) return;
  if (!f.endsWith(".fsproj", Qt::CaseInsensitive)) {
    f += ".fsproj";  // (the dialog asked about the name as typed)
    if (QFileInfo::exists(f) &&
        QMessageBox::question(this, tr("Создать проект"), tr("Файл «%1» уже есть. Заменить его?").arg(QFileInfo(f).fileName())) != QMessageBox::Yes)
      return;
  }
  project_ = Project::create(f);
  if (doc_->hasBoard() && !doc_->path().isEmpty()) {
    project_->add(doc_->path());
    project_->setOpened(doc_->path());
  }
  saveProject();
  projectPanel_->setProject(project());
  AppSettings::addRecentFile(project_->path());
  projectPanel_->refreshHistory();
  updateTitle();
}

void MainWindow::copyProject() {
  if (!project_) return;
  QString dir = QFileDialog::getExistingDirectory(this, tr("Скопировать проект в папку"));
  if (dir.isEmpty()) return;
  const auto [copied, left, beside] = project_->copyTo(dir);
  if (!left.isEmpty())
    warn(tr("Скопировать проект"), tr("Не скопированы (файла нет, в папке уже есть такой, или в неё нельзя записать): %1").arg(left.join(", ")));
  if (!beside) warn(tr("Скопировать проект"), tr("Правила, сигналы или модель части дизайнов (.xrdesign, .xrtopo) не скопированы."));
  showHint(tr("Скопировано файлов: %1").arg(copied));
}

void MainWindow::importDesign() {
  if (!maybeSave()) return;
  QString f = QFileDialog::getOpenFileName(this, tr("Импорт дизайна"), project_ ? project_->dir() : QString(),
                                           tr("Дизайны (*.kicad_pcb *.dsn *.pcb *.PCB *.fst);;Все файлы (*)"));
  if (f.isEmpty()) return;
  f = QFileInfo(f).absoluteFilePath();
  if (project_ && project_->onDisk()) {
    project_->add(f);
    saveProject();
    if (openDesign(f)) AppSettings::addRecentFile(project_->path());
    return;
  }
  openFile(f);
}

bool MainWindow::openLastFile() {
  if (!AppSettings::openLastProject()) return false;
  auto recent = AppSettings::recentFiles();
  if (recent.empty() || !QFileInfo::exists(recent.front().path)) return false;
  if (openFile(recent.front().path)) return true;
  if (openCancelled_) return false;
  // A file that does not read is not tried again at the next start (it stays on the disk, and opens by hand).
  AppSettings::removeRecentFile(recent.front().path);
  return false;
}

void MainWindow::open() {
  if (!maybeSave()) return;
  QString start = project_ ? project_->dir() : QFileInfo(doc_->path()).absolutePath();
  QString f = QFileDialog::getOpenFileName(
      this, tr("Открыть"), start,
      tr("Проекты и дизайны (*.fsproj *.fst *.fsx *.kicad_pcb *.dsn *.pcb *.PCB);;Проект TopoR (*.fsproj);;") + kBoardFilter);
  if (!f.isEmpty()) openFile(f);
}

void MainWindow::openExamples() {
  if (!maybeSave()) return;
  QString dir = QDir::home().filePath("Документы/TopoR/Examples");
  if (!QFileInfo::exists(dir)) dir = QDir::homePath();
  QString f = QFileDialog::getOpenFileName(this, tr("Открыть примеры"), dir,
                                           tr("Проекты и дизайны (*.fsproj *.fst *.kicad_pcb *.dsn *.pcb *.PCB)"));
  if (!f.isEmpty()) openFile(f);
}

void MainWindow::closeBoard() {
  if (!maybeSave()) return;
  doc_->setBoard(nullptr, {});
  project_.reset();
  projectPanel_->setProject(nullptr);
  updateTitle();
}

// The topological model next to the board file, when the model is the board's.
void MainWindow::saveTopologyFile(const QString& boardPath) {
  if (auto r = doc_->saveTopologyFile(boardPath); !r)
    doc_->addLog({LogMessage::Kind::Warning, tr("Документ"), tr("Модель не записана: %1").arg(QString::fromStdString(r.error()))});
}

// What is being dragged or pasted lies on the board and is not its yet: a file written now would keep it.
bool MainWindow::heldOver(const QString& title) {
  if (!view_->isDragging()) return false;
  const QString text = tr("Закончите вставку или перетаскивание (Esc — отменить)");
  if (quietError_) *quietError_ = text;
  else showHint(title + ": " + text, 10000);
  return true;
}

bool MainWindow::save() {
  if (!doc_->hasBoard()) return false;
  QString p = doc_->path();
  if (p.isEmpty() || io::detectFormat(p.toStdString()) == io::Format::Unknown) return saveAs();
  if (heldOver(tr("Сохранить"))) return false;
  auto r = io::saveBoard(*doc_->board(), p.toStdString());
  if (!r) {
    warn(tr("Сохранить"), QString::fromStdString(r.error()));
    return false;
  }
  saveTopologyFile(p);
  doc_->undoStack()->setClean();
  showHint(tr("Сохранён %1").arg(p));
  return true;
}

bool MainWindow::saveAs() {
  if (!doc_->hasBoard()) return false;
  QString f = QFileDialog::getSaveFileName(this, tr("Сохранить как"), doc_->path(), kSaveFilter);
  return !f.isEmpty() && saveAs(f);
}

bool MainWindow::saveAs(const QString& f) {
  if (!doc_->hasBoard() || heldOver(tr("Сохранить как"))) return false;
  if (io::detectFormat(f.toStdString()) == io::Format::Ses) {
    warn(tr("Сохранить как"), tr("В файле сессии Specctra (.ses) только разводка, дизайн из него не открыть: выберите другой формат, "
                                 "а сессию запишите командой «Файл › Экспорт › Экспорт дизайна»."));
    return false;
  }
  auto r = io::saveBoard(*doc_->board(), f.toStdString());
  if (!r) {
    warn(tr("Сохранить"), QString::fromStdString(r.error()));
    return false;
  }
  saveTopologyFile(f);
  doc_->setPath(QFileInfo(f).absoluteFilePath());
  doc_->undoStack()->setClean();
  if (project_) {
    project_->add(doc_->path());
    project_->setOpened(doc_->path());
    saveProject();
    projectPanel_->refresh();
  }
  AppSettings::addRecentFile(project_ ? project_->path() : f);
  projectPanel_->refreshHistory();
  updateTitle();
  showHint(tr("Сохранён %1").arg(f));
  return true;
}

void MainWindow::exportDesign() {
  if (!doc_->hasBoard()) return;
  QString f = QFileDialog::getSaveFileName(this, tr("Экспорт дизайна"), exportFolder(), kExportFilter);
  if (f.isEmpty()) return;
  auto r = io::saveBoard(*doc_->board(), f.toStdString());
  if (!r) QMessageBox::warning(this, tr("Экспорт"), QString::fromStdString(r.error()));
  else showHint(tr("Экспортирован %1").arg(f));
}

void MainWindow::importSes() {
  if (!doc_->hasBoard()) return;
  QString f = QFileDialog::getOpenFileName(this, tr("Импорт разводки"), exportFolder(), tr("Specctra SES (*.ses)"));
  if (f.isEmpty()) return;
  auto text = io::readFile(f.toStdString());
  if (!text) {
    QMessageBox::warning(this, tr("Импорт"), QString::fromStdString(text.error()));
    return;
  }
  auto before = doc_->beginEdit();
  if (auto r = io::applySes(*doc_->board(), *text); !r) {
    QMessageBox::warning(this, tr("Импорт"), QString::fromStdString(r.error()));
    return;
  }
  doc_->commitEdit(before, tr("Импорт разводки"));
}

// Where the export and import dialogs open: the project's folder, the design's when there is no project on disk.
QString MainWindow::exportFolder() const {
  return project_ && project_->onDisk() ? project_->dir() : QFileInfo(doc_->path()).absolutePath();
}

void MainWindow::exportGerber() {
  if (!doc_->hasBoard()) return;
  QString d = QFileDialog::getExistingDirectory(this, tr("Папка для файлов производства"), exportFolder());
  if (d.isEmpty()) return;
  auto r = io::writeGerbers(*doc_->board(), d.toStdString());
  if (!r) QMessageBox::warning(this, tr("Gerber"), QString::fromStdString(r.error()));
  else showHint(tr("Файлы Gerber и сверловки записаны в %1").arg(d));
}

void MainWindow::exportSvg() {
  if (!doc_->hasBoard()) return;
  QString f = QFileDialog::getSaveFileName(this, tr("Экспорт SVG"),
                                           exportFolder() + "/" + QFileInfo(doc_->path()).completeBaseName() + ".svg", tr("SVG (*.svg)"));
  if (f.isEmpty()) return;
  auto r = io::writeFile(f.toStdString(), io::writeSvg(*doc_->board()));
  if (!r) QMessageBox::warning(this, tr("SVG"), QString::fromStdString(r.error()));
}

void MainWindow::exportBom() {
  if (!doc_->hasBoard()) return;
  QString f = QFileDialog::getSaveFileName(this, tr("Экспорт BOM"),
                                           exportFolder() + "/" + QFileInfo(doc_->path()).completeBaseName() + ".csv", tr("CSV (*.csv)"));
  if (f.isEmpty()) return;
  if (auto r = io::writeFile(f.toStdString(), io::bomCsv(*doc_->board())); !r)
    QMessageBox::warning(this, tr("BOM"), QString::fromStdString(r.error()));
}

void MainWindow::showSummary() {
  if (!doc_->hasBoard()) return;
  auto* dlg = new QDialog(this);
  dlg->setWindowTitle(tr("Сводная информация"));
  dlg->resize(760, 600);
  auto* lay = new QVBoxLayout(dlg);
  auto* text = new QPlainTextEdit(dlg);
  text->setReadOnly(true);
  text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
  text->setPlainText(QString::fromStdString(io::routingReport(*doc_->board())));
  lay->addWidget(text);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->show();
}

void MainWindow::showHotkeys() {
  auto* dlg = new QDialog(this);
  dlg->setWindowTitle(tr("Горячие клавиши"));
  dlg->resize(640, 700);
  auto* lay = new QVBoxLayout(dlg);
  auto* table = new QTableWidget(dlg);
  table->setColumnCount(2);
  table->setHorizontalHeaderLabels({tr("Имя команды"), tr("Назначено")});
  table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
  table->verticalHeader()->hide();
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  QString group;
  for (auto& i : cmds_->all()) {
    QAction* a = (*cmds_)[i.id];
    if (i.group.isEmpty() || a->shortcuts().isEmpty()) continue;
    int row = table->rowCount();
    if (i.group != group) {
      group = i.group;
      table->insertRow(row);
      auto* g = new QTableWidgetItem(group);
      QFont f = g->font();
      f.setBold(true);
      g->setFont(f);
      table->setItem(row, 0, g);
      ++row;
    }
    table->insertRow(row);
    QStringList keys;
    for (auto& k : a->shortcuts()) keys << k.toString(QKeySequence::NativeText);
    table->setItem(row, 0, new QTableWidgetItem(QString(a->text()).remove('&')));
    table->setItem(row, 1, new QTableWidgetItem(keys.join(", ")));
  }
  lay->addWidget(table);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->show();
}

// ---------------------------------------------------------------- tools

void MainWindow::runDrc() {
  if (!doc_->hasBoard()) return;
  DrcDialog dlg(doc_, this);
  if (dlg.exec() != QDialog::Accepted) return;
  int n = DrcDialog::run(doc_);
  showHint(tr("DRC: нарушений — %1").arg(n));
}

void MainWindow::clearRouting() {
  if (!doc_->hasBoard()) return;
  auto before = doc_->beginEdit();
  doc_->board()->clearRouting(true);
  doc_->commitEdit(before, tr("Удалить разводку"));
}

void MainWindow::pour(bool fill, bool clear, const QString& title) {
  if (!doc_->hasBoard()) return;
  auto before = doc_->beginEdit();
  if (clear) clearZoneFills(*doc_->board());
  if (fill) {
    auto st = fillZones(*doc_->board());
    showHint(tr("Залито областей: %1, полигонов: %2, удалено островков: %3")
                 .arg(st.zones)
                 .arg(st.polygons)
                 .arg(st.islandsRemoved));
  }
  doc_->commitEdit(before, title);
}

void MainWindow::pourSelected(int how) {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  std::vector<int> zones;
  bool solid = false;  // (an area that is always copper among them: a stripe, solid copper — nothing to pour)
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Zone) {
      if (b.zones[r.index].alwaysCopper()) solid = true;
      else zones.push_back(r.index);
    }
  if (zones.empty()) {
    showHint(solid ? tr("Линия, дуга и сплошная медь — всегда медь: заливать нечего") : tr("Выделите области металлизации"));
    return;
  }
  auto before = doc_->beginEdit();
  ZoneFillOptions o;
  for (int z : zones) {
    // Z toggles: filled areas lose their fill, empty ones are poured.
    bool filled = !b.zones[z].filled.empty();
    if (how != 0 || filled) b.zones[z].filled.clear();
    if (how == 2 || (how == 0 && !filled)) o.only.push_back(z);
  }
  if (!o.only.empty()) fillZones(b, o);
  doc_->commitEdit(before, how == 1 ? tr("Удалить заливку") : how == 2 ? tr("Перезалить") : tr("Залить"));
}

void MainWindow::showContextMenu(QPoint globalPos) {
  if (!doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  QMenu m(this);
  Commands& c = *cmds_;
  // In a tool the menu offers the way back first.
  if (view_->mode() != Mode::Select && view_->mode() != Mode::Freestyle) {
    m.addAction(tr("Вернуться в основной режим редактора"), this, [this] {
      view_->cancelTool();
      view_->setMode(Mode::Select);
    });
    m.exec(globalPos);
    return;
  }
  auto items = doc_->selectedItems();
  auto comps = doc_->selectedComponents();
  bool tracks = false, vias = false, zones = false, pads = false;
  int net = kNoNet;
  for (ItemRef r : items) {
    tracks |= r.type == ItemType::Track;
    vias |= r.type == ItemType::Via;
    zones |= r.type == ItemType::Zone;
    pads |= r.type == ItemType::Pad;
    if (net == kNoNet) net = itemNet(b, r);
  }
  c.fill(&m, {"Accel_Cut", "Accel_Copy", "Accel_Duplicate", "Accel_Paste", "Accel_Delete"});
  if (!items.empty() || !comps.empty()) m.addSeparator();
  if (tracks) m.addAction(tr("Выделить весь проводник"), view_, &BoardView::selectWire);
  if (tracks || vias || pads || zones) m.addAction(tr("Выделить всю цепь"), view_, &BoardView::selectNet);
  if (tracks || vias || !comps.empty()) m.addAction(c["Accel_Fix"]);
  if (tracks || vias) m.addAction(c["Cmd_FlexFix"]);
  if (tracks) c.fill(&m, {"Accel_Width", "Accel_Layer", "Accel_Reduce", "Accel_Serpent"});
  if (tracks || vias || pads || zones) m.addAction(c["Accel_ChangeNet"]);
  if (!comps.empty() || tracks || vias || zones) {
    c.fill(m.addMenu(tr("Повернуть")), {"Accel_RotateLeft", "Accel_RotateRight", "Cmd_RotateAngle"});
    c.fill(m.addMenu(tr("Перевернуть")), {"Accel_FlipHorizontally", "Accel_FlipVertically"});
  }
  if (!comps.empty() || vias) m.addAction(c["Accel_Unlink"]);
  if (zones) c.fill(&m, {"Accel_Pour", "Accel_UnPourWithRestore", "Cmd_RePour"});
  if (net != kNoNet) {
    m.addSeparator();
    QString name = QString::fromStdString(b.nets[net].name);
    m.addAction(tr("Задать для цепи особый цвет..."), this, [this, name] {
      QColor col = QColorDialog::getColor(Qt::red, this, tr("Особый цвет цепи %1").arg(name));
      if (!col.isValid()) return;
      auto& list = doc_->display().netColors;
      std::erase_if(list, [&](const NetColor& nc) { return nc.net == name.toStdString(); });
      list.push_back({name.toStdString(), uint32_t(col.rgb() & 0xffffff)});
      doc_->display().colorNets = true;
      doc_->displayChanged();
    });
    m.addAction(tr("Сбросить особые цвета цепей"), this, [this] {
      doc_->display().netColors.clear();
      doc_->displayChanged();
    });
    m.addAction(tr("Добавить в фильтр отображения связей"), this, [this, name] {
      auto& list = doc_->display().netlineNets;
      if (!r::contains(list, name.toStdString())) list.push_back(name.toStdString());
      doc_->display().filterNetlines = true;
      doc_->displayChanged();
    });
    m.addAction(tr("Очистить фильтр отображения связей"), this, [this] {
      doc_->display().netlineNets.clear();
      doc_->display().filterNetlines = false;
      doc_->displayChanged();
    });
  }
  // Autoprocedures, with their sub-modes.
  m.addSeparator();
  auto group = [&](const QString& title, const QString& id) {
    QMenu* sub = m.addMenu(title);
    for (const QString& s : c.group(id)->subs) sub->addAction(c[s]);
  };
  group(tr("Рассчитать форму проводников"), "Accel_RecalcWires");
  group(tr("Переложить проводники"), "Accel_RefineWires");
  group(tr("Выполнить подвижку"), "Accel_AutoStart");
  m.exec(globalPos);
}

void MainWindow::describeSelection() {
  if (!doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  auto items = doc_->selectedItems();
  auto comps = doc_->selectedComponents();
  Unit u = doc_->unit();
  auto len = [&](double nm) { return formatLength(nm, u, 3); };
  auto netName = [&](int n) { return n >= 0 ? QString::fromStdString(b.nets[n].name) : tr("(без цепи)"); };
  QString text;
  if (items.size() == 1 && comps.empty()) {
    ItemRef r = items[0];
    switch (r.type) {
      case ItemType::Track: {
        // TopoR's Status_Wire: «%1 Сегмент: dx:%2, dy:%3. Длина сегмента: %4 [%5]».
        const Track& t = b.tracks[r.index];
        Vec2 d = t.b.v() - t.a.v();
        double l = t.length();
        text = tr("%1 Сегмент: dx:%2, dy:%3. Длина сегмента: %4 [%5]")
                   .arg(netName(t.net), len(std::abs(d.x)), len(std::abs(d.y)), len(l), unitName(u));
        break;
      }
      case ItemType::Via: text = tr("Переход, цепь %1").arg(netName(b.vias[r.index].net)); break;
      case ItemType::Pad: text = tr("Контакт %1, цепь %2").arg(QString::fromStdString(b.pads[r.index].number), netName(b.pads[r.index].net)); break;
      case ItemType::Zone: text = tr("Область металлизации, цепь %1").arg(netName(b.zones[r.index].net)); break;
      case ItemType::Keepout:
        text = b.keepouts[r.index].role == Keepout::Role::Route ? tr("Запрет трассировки") : tr("Запрет размещения");
        break;
      case ItemType::Text: {
        const Text& t = b.texts[size_t(r.index)];
        text = t.isLabel() ? tr("Ярлык %1 компонента %2 «%3»")
                                 .arg(QString::fromStdString(t.attr), QString::fromStdString(b.components[size_t(t.component)].ref),
                                      QString::fromStdString(t.text))
                           : tr("Надпись «%1»").arg(QString::fromStdString(t.text));
        break;
      }
      case ItemType::Detail: {
        LayerId l = b.graphics[r.index].layer;
        text = l >= 0 && b.layers[l].kind == LayerKind::Edge ? tr("Контур платы")
                                                              : tr("Деталь на слое %1").arg(QString::fromStdString(b.layers[l].name));
        break;
      }
    }
  } else if (comps.size() == 1 && items.size() <= 1) {
    const Component& c = b.components[comps[0]];
    text = tr("Компонент %1 %2").arg(QString::fromStdString(c.ref), QString::fromStdString(c.value));
  } else if (!items.empty() || !comps.empty()) {
    text = tr("Выделено объектов: %1").arg(items.size() + comps.size());
  }
  hint_ = text;
  stHint_->setText(text);
}

AutorouteWindow* MainWindow::autorouteWindow() {
  if (!autoroute_) {
    autoroute_ = new AutorouteWindow(doc_, this);
    connect(autoroute_, &AutorouteWindow::sketchChanged, view_, &BoardView::setRouteSketch);
    // Variants go next to the project (or the design) and into «Варианты автотрассировки».
    autoroute_->setProjectHooks(
        [this] { return project_ ? project_->dir() : QFileInfo(doc_->path()).absolutePath(); },
        [this](const QString& f) {
          if (!project_) return;
          project_->add(f, true);
          saveProject();
          projectPanel_->refresh();
        });
  }
  return autoroute_;
}

void MainWindow::autoroute() {
  if (!doc_->hasBoard()) return;
  AutorouteWindow* w = autorouteWindow();
  w->show();
  w->raise();
  w->activateWindow();
}

// F12. While its window is open the editor's tools and automatic procedures are off but the ruler, as in TopoR; while
// it runs, everything but the view, the help, the summary and closing.
AutoplaceWindow* MainWindow::autoplaceWindow() {
  if (autoplace_) return autoplace_;
  autoplace_ = new AutoplaceWindow(doc_, this);
  autoplace_->setGate([this](std::shared_ptr<std::atomic<bool>> cancel, QFutureWatcherBase* watcher) {
    if (!beginProcedure(tr("Автоматическое размещение"), std::move(cancel))) return false;
    procedureRuns(watcher);
    return true;
  });
  connect(autoplace_, &AutoplaceWindow::shown, this, &MainWindow::placingChanged);
  connect(autoplace_, &AutoplaceWindow::runningChanged, this, [this](bool on) {
    if (!on) proc_.reset();  // (its result is on the board already: the board changed under it by itself alone)
    placingChanged();
  });
  connect(autoplace_, &AutoplaceWindow::areaChanged, this, &MainWindow::placingChanged);
  connect(autoplace_, &AutoplaceWindow::status, this, [this](const QString& s) { showHint(s); });
  connect(view_, &BoardView::placementAreaChanged, autoplace_, &AutoplaceWindow::setArea);
  return autoplace_;
}

void MainWindow::autoplace() {
  if (!doc_->hasBoard()) return;
  AutoplaceWindow* w = autoplaceWindow();
  w->show();
  w->raise();
  w->activateWindow();
}

void MainWindow::placingChanged() {
  const bool open = autoplace_->isVisible(), running = autoplace_->running();
  if (open || running) view_->showPlacementArea(autoplace_->area(), !running);
  else view_->hidePlacementArea();
  for (QDockWidget* d : findChildren<QDockWidget*>())
    if (d->widget() && d->objectName() != "display_control") d->widget()->setEnabled(!running);
  if (autoroute_) autoroute_->setEnabled(!open && !running);
  if (!open && !running) {
    cmds_->setAllowed({});
    return;
  }
  cmds_->setAllowed([this, running](const QString& id) {
    static const QStringList kAlways{"Accel_PT",   "Accel_Zoom",       "Accel_Toggle",         "Accel_View",    "Accel_SetActiveLayer", "Accel_ColorScheme_", "Accel_VisibilityScheme_",
                                     "Accel_Prev", "Accel_Next",       "Accel_Help",           "Cmd_Features",  "Cmd_HotkeysHelp",      "Cmd_HomePage",       "Cmd_About",
                                     "Cmd_Summary", "Cmd_CloseProject", "Cmd_Exit"};
    static const QStringList kStopped{"Accel_File",  "Cmd_NewProject", "Cmd_Open",   "Cmd_SaveAs",   "Cmd_Import", "Cmd_Export", "Cmd_Gerber",       "Cmd_Drill",
                                      "Accel_Print", "Accel_Undo",     "Accel_Redo", "Accel_Measure", "Cmd_Measure", "Cmd_Settings", "Accel_ShowDPE", "Cmd_MsgFilter"};
    auto of = [&](const QStringList& ids) { return r::any_of(ids, [&](const QString& s) { return id.startsWith(s); }); };
    return of(kAlways) || (!running && of(kStopped));
  });
}

// F6. The whole board is re-laid on the topological model (the wires led by cheaper paths over the
// triangulation, between other wires if need be), and then, when layer changes are asked for, among the copper
// as it lies — that search moves a wire between through pads and vias to another layer and drops the vias left
// over. Selected wires go the second way alone.
void MainWindow::refine(bool changeLayers) {
  if (!doc_->hasBoard()) return;
  const bool selected = r::contains(doc_->selectedItems(), ItemType::Track, &ItemRef::type);
  if (!selected && QSettings().value("topo/model", true).toBool()) refineModel(changeLayers);
  else refineTracks(changeLayers);
}

void MainWindow::refineModel(bool thenLayers) {
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  if (!beginProcedure(tr("Перекладка проводников"), cancel)) return;
  // (The double crossings the model's build took apart: said with the result.)
  const int untangledBefore = std::exchange(doc_->topology().untangled, 0);
  auto topo = std::make_shared<topo::Topology>(doc_->topology());  // a copy, with the ids given
  auto work = std::make_shared<Board>(*doc_->board());
  auto* dlg = new QProgressDialog(tr("Перекладка по модели..."), tr("Остановить"), 0, 0, this);
  dlg->setWindowModality(Qt::WindowModal);
  dlg->setMinimumDuration(300);
  connect(dlg, &QProgressDialog::canceled, this, [cancel] { cancel->store(true); });
  auto* watcher = new QFutureWatcher<topo::RefineModelResult>(this);
  connect(watcher, &QFutureWatcher<topo::RefineModelResult>::finished, this, [this, watcher, dlg, work, topo, cancel, chained = thenLayers, untangledBefore] {
    topo::RefineModelResult res = watcher->result();
    const bool thenLayers = chained && !cancel->load();  // («Остановить» stops the stage after too)
    dlg->close();
    dlg->deleteLater();
    watcher->deleteLater();
    if (!endProcedure()) return;
    doc_->clearLog(tr("Перекладка проводников"));
    for (auto& l : res.log) doc_->addLog({LogMessage::Kind::Info, tr("Перекладка проводников"), QString::fromStdString(l)});
    if (!res.drawn) {
      showTopologyViolations(*work, *topo, res.violations, tr("Перекладка"));
      emit procedureFinished(tr("Перекладка проводников"), tr("прервана: топологических нарушений %1").arg(res.violations.size()), false);
      return;
    }
    auto before = doc_->beginEdit();
    Board& b = *doc_->board();
    b.tracks = work->tracks;
    b.zips = work->zips;  // (the pairs' axes are redrawn with their conductors)
    b.vias = work->vias;
    b.zones = work->zones;
    doc_->clearSelection();  // the tracks are other tracks now: an index names another one, or none
    doc_->commitEdit(before, tr("Перекладка проводников"), false);
    const int untangled = untangledBefore + res.untangled;
    topo->untangled = 0;
    doc_->setTopology(std::make_unique<topo::Topology>(std::move(*topo)));
    const QString text = tr("Перекладка по модели: переложено %1 из %2 (клинчей %3), переходов убрано %11, в металлизации убрано %13, ветвлений создано %4, слито %5, сдвинуто %6, пересажено %12; конфликтов %7 → %8; длина %9 → %10 мм")
                 .arg(res.relaid)
                 .arg(res.wires)
                 .arg(res.clinches)
                 .arg(res.branches)
                 .arg(res.branchesMerged)
                 .arg(res.junctionMoves)
                 .arg(res.conflictsBefore)
                 .arg(res.conflictsAfter)
                 .arg(res.lengthBefore / 1e6, 0, 'f', 1)
                 .arg(res.lengthAfter / 1e6, 0, 'f', 1)
                 .arg(res.viasRemoved)
                 .arg(res.reattached)
                 .arg(res.zoneTracksRemoved) +
                 (untangled > 0 ? tr("; распутано двойных пересечений: %1").arg(untangled) : QString()) +
                 (res.ledOut > 0 ? tr("; выведено из чужой меди проводников: %1").arg(res.ledOut) : QString()) +
                 (res.spareLinks > 0 ? tr("; снято лишних проводников (дубли, петли): %1, переходов %2").arg(res.spareLinks).arg(res.spareVias) : QString());
    showHint(text, 10000);
    emit procedureFinished(tr("Перекладка проводников"), text, thenLayers);
    if (thenLayers) refineTracks(true);
  });
  procedureRuns(watcher);
  watcher->setFuture(QtConcurrent::run([work, topo, cancel] {
    topo::RefineModelOptions o;
    o.cancel = cancel.get();
    return topo::refineModel(*work, *topo, o);
  }));
}

void MainWindow::refineTracks(bool changeLayers) {
  if (!doc_->hasBoard()) return;
  // The selected wires, or all of them.
  topo::RefineOptions o;
  o.changeLayers = changeLayers;
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track) o.tracks.push_back(r.index);
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  if (!beginProcedure(tr("Перекладка проводников"), cancel)) return;
  auto work = std::make_shared<Board>(*doc_->board());
  auto* dlg = new QProgressDialog(tr("Перекладка проводников..."), tr("Остановить"), 0, 100, this);
  dlg->setWindowModality(Qt::WindowModal);
  dlg->setMinimumDuration(300);
  connect(dlg, &QProgressDialog::canceled, this, [cancel] { cancel->store(true); });
  auto* watcher = new QFutureWatcher<topo::RefineResult>(this);
  connect(watcher, &QFutureWatcher<topo::RefineResult>::finished, this, [this, watcher, dlg, work] {
    topo::RefineResult res = watcher->result();
    dlg->close();
    dlg->deleteLater();
    watcher->deleteLater();
    if (!endProcedure()) return;
    if (res.improved) {
      auto before = doc_->beginEdit();
      Board& b = *doc_->board();
      b.tracks = work->tracks;
      b.zips = work->zips;  // (the pairs' axes are redrawn with their conductors)
      b.vias = work->vias;
      doc_->clearSelection();
      doc_->commitEdit(before, tr("Перекладка проводников"));
    }
    QString text = tr("Перекладка проводников: улучшено %1 из %2 (на другой слой %3), удалено переходов %4; длина %5 → %6 мм")
                       .arg(res.improved)
                       .arg(res.wires)
                       .arg(res.layerChanges)
                       .arg(res.viasRemoved)
                       .arg(res.lengthBefore / 1e6, 0, 'f', 1)
                       .arg(res.lengthAfter / 1e6, 0, 'f', 1);
    doc_->clearLog(tr("Перекладка проводников"));
    doc_->addLog({LogMessage::Kind::Info, tr("Перекладка проводников"), text});
    showHint(text, 10000);
    emit procedureFinished(tr("Перекладка проводников"), text, false);
  });
  QPointer<QProgressDialog> dp(dlg);
  procedureRuns(watcher);
  watcher->setFuture(QtConcurrent::run([work, o, cancel, dp]() mutable {
    o.cancel = cancel.get();
    o.progress = [dp](int done, int total, const std::string&) {
      QMetaObject::invokeMethod(qApp, [dp, done, total] {
        if (dp) dp->setValue(total ? done * 100 / total : 0);
      }, Qt::QueuedConnection);
    };
    return topo::refine(*work, o);
  }));
}

// A tool stopped by the model's violations: they go to the message list, the wires concerned are
// selected, the board stays as it is.
void MainWindow::showTopologyViolations(const Board& b, const topo::Topology& t, const std::vector<topo::Violation>& vs, const QString& what) {
  auto drc = topo::topologyViolations(b, t, vs);
  std::vector<ItemRef> sel;
  for (const DrcViolation& v : drc) {
    if (v.a.type == ItemType::Track) sel.push_back(v.a);
    if (v.hasB) sel.push_back(v.b);
  }
  r::sort(sel, {}, [](ItemRef x) { return std::pair(x.type, x.index); });
  sel.erase(r::unique(sel).begin(), sel.end());
  doc_->setDrc(drc);
  doc_->setSelection(sel, {});
  showHint(tr("%1 прервана: топологических нарушений %2 (проводники выделены, см. окно сообщений)").arg(what).arg(drc.size()), 10000);
}

void MainWindow::optimize(bool components, bool thenRefine) {
  if (!doc_->hasBoard()) return;
  if (!components && QSettings().value("topo/model", true).toBool()) {
    optimizeModel(thenRefine);
    return;
  }
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  if (!beginProcedure(tr("Подвижка"), cancel)) return;
  auto work = std::make_shared<Board>(*doc_->board());
  auto* dlg = new QProgressDialog(tr("Подвижка..."), tr("Остановить"), 0, 100, this);
  dlg->setWindowModality(Qt::WindowModal);
  dlg->setMinimumDuration(300);
  connect(dlg, &QProgressDialog::canceled, this, [cancel] { cancel->store(true); });
  auto* watcher = new QFutureWatcher<topo::OptimizeResult>(this);
  connect(watcher, &QFutureWatcher<topo::OptimizeResult>::finished, this, [this, watcher, dlg, work, cancel, chained = thenRefine] {
    topo::OptimizeResult res = watcher->result();
    const bool thenRefine = chained && !cancel->load();  // («Остановить» stops the stage after too)
    dlg->close();
    dlg->deleteLater();
    watcher->deleteLater();
    if (!endProcedure()) return;
    auto before = doc_->beginEdit();
    Board& b = *doc_->board();
    b.components = work->components;
    b.pads = work->pads;
    b.texts = work->texts;  // (the components' labels go with them)
    b.tracks = work->tracks;
    b.zips = work->zips;  // (the pairs' axes are redrawn with their conductors)
    b.vias = work->vias;
    doc_->commitEdit(before, tr("Подвижка"));
    doc_->clearLog(tr("Подвижка"));
    for (auto& l : res.log) doc_->addLog({LogMessage::Kind::Info, tr("Подвижка"), QString::fromStdString(l)});
    const QString text = tr("Подвижка: переходов %1, ветвлений %7, компонентов %2; конфликтов %3 → %4; длина %5 → %6 мм")
                 .arg(res.viaMoves)
                 .arg(res.componentMoves)
                 .arg(res.conflictsBefore)
                 .arg(res.conflictsAfter)
                 .arg(res.lengthBefore / 1e6, 0, 'f', 1)
                 .arg(res.lengthAfter / 1e6, 0, 'f', 1)
                 .arg(res.junctionMoves);
    showHint(text, 10000);
    emit procedureFinished(tr("Подвижка"), text, thenRefine);
    if (thenRefine) refine(true);
  });
  QPointer<QProgressDialog> dp(dlg);
  procedureRuns(watcher);
  watcher->setFuture(QtConcurrent::run([work, components, cancel, dp] {
    topo::OptimizeOptions o;
    o.components = components;
    o.cancel = cancel.get();
    o.progress = [dp](int done, int total, const std::string& stage) {
      QMetaObject::invokeMethod(qApp, [dp, done, total, stage] {
        if (!dp) return;
        dp->setLabelText(QString::fromStdString(stage));
        dp->setValue(total ? done * 100 / total : 0);
      }, Qt::QueuedConnection);
    };
    return topo::optimize(*work, o);
  }));
}

// F7 on the topological model: the vias and branch points relax in the model, the realiser draws once
// at the end (ModelTools.h). Stopped by a violation, nothing changes and the wires concerned are shown.
void MainWindow::optimizeModel(bool thenRefine) {
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  if (!beginProcedure(tr("Подвижка"), cancel)) return;
  // (The double crossings the model's build took apart: said with the result.)
  const int untangledBefore = std::exchange(doc_->topology().untangled, 0);
  auto topo = std::make_shared<topo::Topology>(doc_->topology());  // a copy, with the ids given
  auto work = std::make_shared<Board>(*doc_->board());
  auto* dlg = new QProgressDialog(tr("Подвижка по модели..."), tr("Остановить"), 0, 0, this);
  dlg->setWindowModality(Qt::WindowModal);
  dlg->setMinimumDuration(300);
  connect(dlg, &QProgressDialog::canceled, this, [cancel] { cancel->store(true); });
  auto* watcher = new QFutureWatcher<topo::OptimizeModelResult>(this);
  connect(watcher, &QFutureWatcher<topo::OptimizeModelResult>::finished, this, [this, watcher, dlg, work, topo, cancel, chained = thenRefine, untangledBefore] {
    topo::OptimizeModelResult res = watcher->result();
    const bool thenRefine = chained && !cancel->load();  // («Остановить» stops the stage after too)
    dlg->close();
    dlg->deleteLater();
    watcher->deleteLater();
    if (!endProcedure()) return;
    doc_->clearLog(tr("Подвижка"));
    for (auto& l : res.log) doc_->addLog({LogMessage::Kind::Info, tr("Подвижка"), QString::fromStdString(l)});
    if (!res.drawn) {
      showTopologyViolations(*work, *topo, res.violations, tr("Подвижка"));
      emit procedureFinished(tr("Подвижка"), tr("прервана: топологических нарушений %1").arg(res.violations.size()), false);
      return;
    }
    auto before = doc_->beginEdit();
    Board& b = *doc_->board();
    b.tracks = work->tracks;
    b.zips = work->zips;  // (the pairs' axes are redrawn with their conductors)
    b.vias = work->vias;
    b.zones = work->zones;
    doc_->clearSelection();  // the tracks are other tracks now: an index names another one, or none
    doc_->commitEdit(before, tr("Подвижка"), false);
    const int untangled = untangledBefore + res.untangled;
    topo->untangled = 0;
    doc_->setTopology(std::make_unique<topo::Topology>(std::move(*topo)));
    const QString text = tr("Подвижка по модели: переходов %1, ветвлений %2; итераций %3 (откатов %4); конфликтов %5 → %6; длина %7 → %8 мм")
                     .arg(res.viaMoves)
                     .arg(res.junctionMoves)
                     .arg(res.iterations)
                     .arg(res.rollbacks)
                     .arg(res.conflictsBefore)
                     .arg(res.conflictsAfter)
                     .arg(res.lengthBefore / 1e6, 0, 'f', 1)
                     .arg(res.lengthAfter / 1e6, 0, 'f', 1) +
                 (res.stats.narrowedWires > 0 ? tr("; заужено проводников: %1").arg(res.stats.narrowedWires) : QString()) +
                 (untangled > 0 ? tr("; распутано двойных пересечений: %1").arg(untangled) : QString()) +
                 (res.ledOut > 0 ? tr("; выведено из чужой меди проводников: %1").arg(res.ledOut) : QString()) +
                 (res.spareLinks > 0 ? tr("; снято лишних проводников (дубли, петли): %1, переходов %2").arg(res.spareLinks).arg(res.spareVias) : QString());
    showHint(text, 10000);
    emit procedureFinished(tr("Подвижка"), text, thenRefine);
    if (thenRefine) refine(true);
  });
  procedureRuns(watcher);
  watcher->setFuture(QtConcurrent::run([work, topo, cancel] {
    topo::OptimizeModelOptions o;
    o.cancel = cancel.get();
    return topo::optimizeModel(*work, *topo, o);
  }));
}

}  // namespace xr::gui
