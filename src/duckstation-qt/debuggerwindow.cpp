// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "debuggerwindow.h"
#include "debuggermodels.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtutils.h"

#include "core/bus.h"
#include "core/core.h"
#include "core/cpu_code_cache.h"
#include "core/cpu_core_private.h"
#include "core/cpu_disasm.h"
#include "core/settings.h"
#include "core/system.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/small_string.h"
#include "common/string_util.h"

#include "util/ini_settings_interface.h"
#include "util/translation.h"

#include <fmt/format.h>

#include <tuple>

#include <QtCore/QPointer>
#include <QtCore/QSignalBlocker>
#include <QtGui/QClipboard>
#include <QtGui/QCursor>
#include <QtGui/QFontDatabase>
#include <QtGui/QGuiApplication>
#include <QtWidgets/QAbstractScrollArea>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QInputDialog>

#include "moc_debuggerwindow.cpp"

using namespace Qt::StringLiterals;

LOG_CHANNEL(Host);

static constexpr int TIMER_REFRESH_INTERVAL_MS = 100;
static constexpr const char* BREAKPOINTS_SECTION = "Breakpoints";
static constexpr const char* WINDOW_STATE_KEY = "DebuggerWindowState";

DebuggerWindow::DebuggerWindow(QWidget* parent /* = nullptr */)
  : QMainWindow(parent), m_active_memory_region(Bus::MemoryRegion::Count)
{
  m_ui.setupUi(this);
  setupAdditionalUi();
  restoreWindowState();
  connectSignals();
  createModels();
  setMemoryViewRegion(Bus::MemoryRegion::RAM);
  if (QtHost::IsSystemValid())
  {
    m_game_serial = QtHost::GetCurrentGameSerial();
    loadGameSettings(false);
    loadSymbols(QtHost::GetCurrentGamePath(), QtHost::GetCurrentExeOverride());

    if (QtHost::IsSystemPaused())
      onSystemPaused();
    else
      setUIEnabled(false, true);
  }
  else
  {
    onSystemDestroyed();
  }
}

DebuggerWindow::~DebuggerWindow() = default;

void DebuggerWindow::onSystemStarted(const QString& path, const QString& serial, const QString& title, GameHash hash,
                                     const QString& exe_override)
{
  Q_UNUSED(serial);
  Q_UNUSED(title);
  Q_UNUSED(hash);

  if (m_game_serial != serial)
  {
    m_game_serial = serial;
    loadGameSettings(true);
  }

  // Boot doesn't send systemGameChanged.
  loadSymbols(path, exe_override);
  setUIEnabled(false, true);

  // RAM size and region pointers aren't valid until the system has started.
  setMemoryViewRegion(std::exchange(m_active_memory_region, Bus::MemoryRegion::Count));
}

void DebuggerWindow::onSystemDestroyed()
{
  m_game_serial.clear();
  loadGameSettings(false);
  m_symbols.clear();
  updateSymbolUI();
  refreshBreakpointList({});
  m_call_stack_model->clear();
  m_threads_model->clear();
  setUIEnabled(false, false);
}

void DebuggerWindow::onSystemGameChanged(const QString& path, const QString& serial, const QString& title,
                                         GameHash hash, const QString& exe_override)
{
  Q_UNUSED(title);
  Q_UNUSED(hash);

  if (m_game_serial != serial)
  {
    m_game_serial = serial;
    loadGameSettings(true);
  }
  loadSymbols(path, exe_override);
}

void DebuggerWindow::onSystemPaused()
{
  setUIEnabled(true, true);
  refreshAll();

  m_ui.actionPause->setChecked(true);
}

void DebuggerWindow::onSystemResumed()
{
  setUIEnabled(false, true);
  m_ui.codeView->invalidatePC();
  m_ui.actionPause->setChecked(false);
}

void DebuggerWindow::reportMessage(const QString& message)
{
  m_ui.statusbar->showMessage(message, 0);
}

bool DebuggerWindow::loadSymbolsFile(std::string path, Error* error)
{
  SymbolFile::SymbolList symbols;
  if (!SymbolFile::Load(path.c_str(), &symbols, error))
    return false;
  if (symbols.empty())
  {
    Error::SetStringView(error, "File does not contain usable symbols.");
    return false;
  }

  // Cache physical addresses so cached and uncached code use the same labels.
  for (SymbolFile::Symbol& symbol : symbols)
  {
    if (CPU::GetSegmentForAddress(symbol.address) != CPU::Segment::KSEG2)
      symbol.address = CPU::VirtualAddressToPhysical(symbol.address);
  }

  SymbolFile::SortSymbols(&symbols);
  m_symbols = std::move(symbols);
  m_symbol_path = std::move(path);
  updateSymbolUI();
  reportMessage(tr("Loaded %n symbol(s) from %1.", nullptr, static_cast<int>(m_symbols.size()))
                  .arg(QtUtils::StringViewToQStringView(m_symbol_path)));
  return true;
}

void DebuggerWindow::loadSymbols(const QString& path, const QString& exe_override)
{
  m_symbols.clear();
  updateSymbolUI();
  if (m_symbol_source == SymbolSource::Disabled)
    return;

  if (m_symbol_source == SymbolSource::Manual)
  {
    if (Error error; !loadSymbolsFile(m_symbol_path, &error))
    {
      WARNING_LOG("Failed to load symbols from '{}': {}", m_symbol_path, error.GetDescription());
      reportMessage(tr("Failed to load symbols from %1: %2")
                      .arg(QtUtils::StringViewToQStringView(m_symbol_path))
                      .arg(QtUtils::StringViewToQStringView(error.GetDescription())));
    }
    return;
  }

  // Prefer symbols next to a sideloaded executable over the disc's.
  m_symbol_path.clear();
  const std::string base_path = (exe_override.isEmpty() ? path : exe_override).toStdString();
  if (!base_path.empty())
  {
    std::vector<std::string> candidates;
    if (StringUtil::EqualNoCase(Path::GetExtension(base_path), "elf"))
      candidates.push_back(base_path);
    const std::string elf_path = Path::ReplaceExtension(base_path, "elf");
    if (candidates.empty() || candidates.back() != elf_path)
      candidates.push_back(elf_path);
    candidates.push_back(Path::ReplaceExtension(base_path, "map"));

    for (const std::string& candidate : candidates)
    {
      if (!FileSystem::FileExists(candidate.c_str()))
        continue;
      Error error;
      if (loadSymbolsFile(candidate, &error))
        return;
      WARNING_LOG("Ignoring symbol file '{}': {}", candidate, error.GetDescription());
    }
  }
}

void DebuggerWindow::updateSymbolUI()
{
  m_ui.codeView->setSymbols(&m_symbols);
  m_call_stack_model->invalidateView();
  m_ui.actionAutomaticSymbols->setChecked(m_symbol_source == SymbolSource::Automatic);
  m_ui.actionDisableSymbols->setChecked(m_symbol_source == SymbolSource::Disabled);
  m_ui.actionReloadSymbols->setEnabled(m_symbol_source != SymbolSource::Disabled);
}

std::optional<VirtualMemoryAddress> DebuggerWindow::parseAddress(const QString& str) const
{
  const QString trimmed = str.trimmed();
  const QByteArray name = trimmed.toUtf8();
  if (const auto it =
        std::ranges::find(m_symbols, std::string_view(name.constData(), name.size()), &SymbolFile::Symbol::name);
      it != m_symbols.end())
  {
    // Symbols are stored as physical addresses, go to the cached mirror.
    return (CPU::GetSegmentForAddress(it->address) == CPU::Segment::KSEG2) ?
             it->address :
             CPU::PhysicalAddressToVirtual(it->address, CPU::Segment::KSEG0);
  }

  bool ok;
  const uint value = (trimmed.startsWith("0x"_L1) ? trimmed.mid(2) : trimmed).toUInt(&ok, 16);
  return ok ? std::optional<VirtualMemoryAddress>(value) : std::nullopt;
}

std::optional<VirtualMemoryAddress> DebuggerWindow::promptForAddress(const QString& label)
{
  const QString text = QInputDialog::getText(this, windowTitle(), label);
  if (text.trimmed().isEmpty())
    return std::nullopt;

  const std::optional<VirtualMemoryAddress> address = parseAddress(text);
  if (!address.has_value())
  {
    QtUtils::MessageBoxCritical(this, windowTitle(),
                                tr("Invalid address. It should be a symbol name or in hex (0x12345678 or 12345678)."));
  }

  return address;
}

void DebuggerWindow::timerRefresh()
{
  m_ui.memoryView->forceRefresh();
}

void DebuggerWindow::refreshAll()
{
  m_registers_model->updateValues();
  m_stack_model->invalidateView();
  m_call_stack_model->updateValues();
  m_threads_model->updateValues();
  m_ui.memoryView->forceRefresh();

  m_ui.codeView->setPC(CPU::g_state.pc);
  scrollToPC(false);
}

void DebuggerWindow::scrollToPC(bool center)
{
  return scrollToCodeAddress(CPU::g_state.pc, center);
}

void DebuggerWindow::scrollToCodeAddress(VirtualMemoryAddress address, bool center)
{
  m_ui.codeView->scrollToAddress(address, center);
  m_ui.codeView->setSelectedAddress(address);
}

void DebuggerWindow::onPauseActionTriggered(bool paused)
{
  if (!paused)
  {
    saveCurrentState();
    setUIEnabled(false, true);
  }

  g_core_thread->setSystemPaused(paused);
}

void DebuggerWindow::onRunToCursorTriggered()
{
  std::optional<VirtualMemoryAddress> addr = m_ui.codeView->getSelectedAddress();
  if (!addr.has_value())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("No address selected."));
    return;
  }

  Host::RunOnCoreThread([address = addr.value()]() {
    CPU::AddBreakpoint(CPU::BreakpointType::Execute, address, true, true);
    System::PauseSystem(false);
  });
}

void DebuggerWindow::onGoToPCTriggered()
{
  scrollToPC(true);
}

void DebuggerWindow::onGoToAddressTriggered()
{
  const std::optional<VirtualMemoryAddress> address = promptForAddress(tr("Enter code address or symbol:"));
  if (!address.has_value())
    return;

  // disassembly address should be divisible by 4 so make sure
  scrollToCodeAddress(address.value() & ~3u, true);
}

void DebuggerWindow::onDumpAddressTriggered()
{
  const std::optional<VirtualMemoryAddress> address = promptForAddress(tr("Enter memory address or symbol:"));
  if (!address.has_value())
    return;

  scrollToMemoryAddress(address.value());
}

void DebuggerWindow::onTraceTriggered()
{
  Host::RunOnCoreThread([win = QPointer(this)]() mutable {
    const bool trace_enabled = !CPU::IsTraceEnabled();
    if (trace_enabled)
      CPU::StartTrace();
    else
      CPU::StopTrace();

    Host::RunOnUIThread([win = std::move(win), trace_enabled]() {
      if (!win)
        return;

      if (trace_enabled)
      {
        QtUtils::AsyncMessageBox(
          win, QMessageBox::Critical, win->windowTitle(),
          tr("Trace logging started to cpu_log.txt.\nThis file can be several gigabytes, so be aware of SSD wear."));
      }
      else
      {
        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, win->windowTitle(),
                                 tr("Trace logging to cpu_log.txt stopped."));
      }
    });
  });
}

void DebuggerWindow::onAddBreakpointTriggered()
{
  DebuggerAddBreakpointDialog* const dlg = new DebuggerAddBreakpointDialog(this);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  connect(dlg, &QDialog::accepted, this, [this, dlg] { addBreakpoint(dlg->getType(), dlg->getAddress()); });
  dlg->open();
}

void DebuggerWindow::onToggleBreakpointTriggered()
{
  std::optional<VirtualMemoryAddress> address = m_ui.codeView->getSelectedAddress();
  if (!address.has_value())
    return;

  toggleBreakpoint(address.value());
}

void DebuggerWindow::onClearBreakpointsTriggered()
{
  clearBreakpoints();
}

void DebuggerWindow::onBreakpointListContextMenuRequested()
{
  const QList<QTreeWidgetItem*> selected = m_ui.breakpointsWidget->selectedItems();
  if (selected.size() != 1)
    return;

  const QTreeWidgetItem* item = selected[0];
  const u32 address = item->data(1, Qt::UserRole).toUInt();
  const CPU::BreakpointType type = static_cast<CPU::BreakpointType>(item->data(2, Qt::UserRole).toUInt());

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  menu->addAction(tr("&Remove"), [this, address, type]() { removeBreakpoint(type, address); });
  menu->popup(QCursor::pos());
}

void DebuggerWindow::onBreakpointListItemChanged(QTreeWidgetItem* item, int column)
{
  // checkbox
  if (column != 0)
    return;

  bool ok;
  const uint bp_addr = item->data(1, Qt::UserRole).toUInt(&ok);
  if (!ok)
    return;

  const uint bp_type = item->data(2, Qt::UserRole).toUInt(&ok);
  if (!ok)
    return;

  const bool enabled = (item->checkState(0) == Qt::Checked);

  Host::RunOnCoreThread([bp_addr, bp_type, enabled]() {
    CPU::SetBreakpointEnabled(static_cast<CPU::BreakpointType>(bp_type), bp_addr, enabled);
  });
}

void DebuggerWindow::onStepIntoActionTriggered()
{
  Assert(QtHost::IsSystemPaused());
  saveCurrentState();
  Host::RunOnCoreThread(&System::SingleStepCPU);
}

void DebuggerWindow::onStepOverActionTriggered()
{
  Assert(QtHost::IsSystemPaused());
  saveCurrentState();
  Host::RunOnCoreThread([]() {
    if (!CPU::AddStepOverBreakpoint())
    {
      System::SingleStepCPU();
      return;
    }

    // unpause to let it run to the breakpoint
    System::PauseSystem(false);
  });
}

void DebuggerWindow::onStepOutActionTriggered()
{
  Assert(QtHost::IsSystemPaused());
  saveCurrentState();
  Host::RunOnCoreThread([win = QPointer(this)]() mutable {
    if (!CPU::AddStepOutBreakpoint())
    {
      Host::RunOnUIThread([win = std::move(win)]() {
        if (!win)
          return;

        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, tr("Debugger"),
                                 tr("Failed to add step-out breakpoint, are you in a valid function?"));
      });
      return;
    }

    // unpause to let it run to the breakpoint
    System::PauseSystem(false);
  });
}

void DebuggerWindow::onCodeViewAddressActivated(VirtualMemoryAddress address)
{
  scrollToMemoryAddress(address);
}

void DebuggerWindow::onCodeViewToggleBreakpointActivated(VirtualMemoryAddress address)
{
  toggleBreakpoint(address);
}

void DebuggerWindow::onCodeViewCommentActivated(VirtualMemoryAddress address)
{
  if (!tryFollowLoadStore(address))
    toggleBreakpoint(address);
}

void DebuggerWindow::onCodeViewContextMenuRequested(const QPoint& pt)
{
  const VirtualMemoryAddress address = m_ui.codeView->getAddressAtPoint(pt);
  if (!m_ui.codeView->isAddressSelected(address))
    m_ui.codeView->setSelectedAddress(address);

  const auto [selection_start, selection_end] = m_ui.codeView->getSelectedAddressRange().value();
  const u32 selection_count = ((selection_end - selection_start) / CPU::INSTRUCTION_SIZE) + 1;

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  menu->addAction(QStringLiteral("0x%1").arg(static_cast<uint>(address), 8, 16, QChar('0')))->setEnabled(false);
  menu->addSeparator();

  menu->addAction(QIcon(u":/icons/monochrome/svg/debug-toggle-breakpoint.svg"_s), tr("Toggle &Breakpoint"),
                  [this, address]() { toggleBreakpoint(address); });

  menu->addAction(QIcon(u":/icons/monochrome/svg/debugger-go-to-cursor.svg"_s), tr("&Run To Cursor"), [address]() {
    Host::RunOnCoreThread([address]() {
      CPU::AddBreakpoint(CPU::BreakpointType::Execute, address, true, true);
      g_core_thread->setSystemPaused(false);
    });
  });

  menu->addSeparator();

  const bool can_patch = QtHost::IsSystemPaused();
  QAction* const patch_action =
    menu->addAction(QIcon(u":/icons/monochrome/svg/paint-brush-line.svg"_s), tr("&Patch Instruction"),
                    [this, address]() { startPatchInstruction(address); });
  patch_action->setEnabled(can_patch);

  QAction* const nop_action =
    menu->addAction(QIcon(u":/icons/monochrome/svg/trash-fill.svg"_s),
                    tr("&Nop %n Instruction(s)", nullptr, static_cast<int>(selection_count)),
                    [this, selection_start, selection_end]() { patchInstructions(selection_start, selection_end, 0); });
  nop_action->setEnabled(can_patch);

  menu->addSeparator();
  menu->addAction(QIcon(u":/icons/monochrome/svg/file-copy-line.svg"_s),
                  tr("&Copy %n Instruction(s)", nullptr, static_cast<int>(selection_count)), this,
                  &DebuggerWindow::copySelectedCodeToClipboard);

  menu->addAction(QIcon(u":/icons/monochrome/svg/debugger-go-to-address.svg"_s), tr("View in &Dump"),
                  [this, address]() { scrollToMemoryAddress(address); });

  menu->addAction(QIcon(u":/icons/monochrome/svg/debug-trace-line.svg"_s), tr("&Follow Load/Store"),
                  [this, address]() { tryFollowLoadStore(address); });

  menu->popup(m_ui.codeView->mapToGlobal(pt));
}

void DebuggerWindow::onThreadItemDoubleClicked(const QModelIndex& index)
{
  const std::optional<VirtualMemoryAddress> pc = m_threads_model->getThreadPC(index);
  if (pc.has_value())
    scrollToCodeAddress(pc.value(), true);
}

void DebuggerWindow::onCallStackItemDoubleClicked(const QModelIndex& index)
{
  const CPU::CallStack::Frame* frame = m_call_stack_model->getFrame(index);
  if (!frame)
    return;

  // navigate to code for column 0, stack for 1
  if (index.column() == 0)
    scrollToCodeAddress(frame->address, true);
  else if (index.column() == 1)
    scrollToStackAddress(frame->stack_pointer);
}

void DebuggerWindow::onCallStackContextMenuRequested(const QPoint& pt)
{
  const CPU::CallStack::Frame* frame_ptr = m_call_stack_model->getFrame(m_ui.callStackView->indexAt(pt));
  if (!frame_ptr)
    return;

  const CPU::CallStack::Frame frame = *frame_ptr;
  const SymbolFile::Symbol* symbol = m_call_stack_model->getFrameSymbol(frame);
  const QString symbol_name = symbol ? QString::fromStdString(symbol->name) : QString();

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  menu->addAction(QIcon(u":/icons/monochrome/svg/code-line.svg"_s), tr("Go To &Code"),
                  [this, frame]() { scrollToCodeAddress(frame.address, true); });
  menu->addAction(QIcon(u":/icons/monochrome/svg/stack-line.svg"_s), tr("Go To &Stack"),
                  [this, frame]() { scrollToStackAddress(frame.stack_pointer); });
  menu->addSeparator();

  QAction* const copy_name_action =
    menu->addAction(QIcon(u":/icons/monochrome/svg/file-copy-line.svg"_s), tr("Copy Symbol &Name"),
                    [symbol_name]() { QGuiApplication::clipboard()->setText(symbol_name); });
  copy_name_action->setEnabled(!symbol_name.isEmpty());
  menu->addAction(tr("Copy &Address"),
                  [frame]() { QGuiApplication::clipboard()->setText(QString::asprintf("0x%08X", frame.address)); });
  menu->addAction(tr("Copy &Frame Address"), [frame]() {
    QGuiApplication::clipboard()->setText(QString::asprintf("0x%08X", frame.stack_pointer));
  });

  menu->popup(m_ui.callStackView->viewport()->mapToGlobal(pt));
}

void DebuggerWindow::showValueContextMenu(QAbstractItemView* view, const QModelIndex& index, const QPoint& pt)
{
  if (!index.isValid())
    return;

  const QString text = index.data().toString();
  const std::optional<VirtualMemoryAddress> address = parseAddress(text);

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  menu->addAction(QIcon(u":/icons/monochrome/svg/file-copy-line.svg"_s), tr("&Copy"),
                  [text]() { QGuiApplication::clipboard()->setText(text); });
  QAction* const dump_action =
    menu->addAction(QIcon(u":/icons/monochrome/svg/debugger-go-to-address.svg"_s), tr("View in &Dump"),
                    [this, address]() { scrollToMemoryAddress(address.value()); });
  dump_action->setEnabled(address.has_value());
  menu->popup(view->viewport()->mapToGlobal(pt));
}

void DebuggerWindow::onStackItemDoubleClicked(const QModelIndex& index)
{
  const std::optional<VirtualMemoryAddress> address = m_stack_model->getAddressForIndex(index);
  if (!address.has_value())
    return;

  scrollToMemoryAddress(address.value());
}

void DebuggerWindow::onStackContextMenuRequested(const QPoint& pt)
{
  showValueContextMenu(m_ui.stackView, m_ui.stackView->indexAt(pt), pt);
}

void DebuggerWindow::onRegisterItemDoubleClicked(const QModelIndex& index)
{
  // only editable while paused, $zero is hardwired
  const u32 reg_index = static_cast<u32>(index.row());
  if (!m_ui.actionStepInto->isEnabled() || reg_index == 0 || reg_index >= CPU::NUM_DEBUGGER_REGISTER_LIST_ENTRIES)
    return;

  const CPU::DebuggerRegisterListEntry& reg = CPU::g_debugger_register_list[reg_index];
  const QString reg_name = QString::fromUtf8(reg.name);
  const std::optional<u32> value = QtUtils::PromptForHexValue(
    this, tr("Modify Register"), tr("Enter new value for %1:").arg(reg_name), *reg.value_ptr);
  if (!value.has_value())
    return;

  if (reg.value_ptr == &CPU::g_state.pc && !Common::IsAlignedPow2(value.value(), 4))
  {
    QtUtils::MessageBoxCritical(this, tr("Modify Register"), tr("The PC must be a 4-byte aligned address."));
    return;
  }

  Host::RunOnCoreThread([win = QPointer(this), reg_index, reg_name, value = value.value()]() mutable {
    if (!System::IsValid())
      return;

    u32* const value_ptr = CPU::g_debugger_register_list[reg_index].value_ptr;
    if (value_ptr == &CPU::g_state.pc)
    {
      CPU::SetPC(value);
    }
    else
    {
      *value_ptr = value;
      if (value_ptr == &CPU::g_state.cop0_regs.sr.bits)
        CPU::UpdateMemoryPointers();
    }

    Host::RunOnUIThread([win = std::move(win), reg_name, value]() {
      if (!win)
        return;

      win->refreshAll();
      win->reportMessage(tr("Set %1 to 0x%2.").arg(reg_name).arg(static_cast<uint>(value), 8, 16, QChar('0')));
    });
  });
}

void DebuggerWindow::onRegisterContextMenuRequested(const QPoint& pt)
{
  // Always use the value, not the register name.
  showValueContextMenu(m_ui.registerView, m_ui.registerView->indexAt(pt).siblingAtColumn(1), pt);
}

void DebuggerWindow::startPatchInstruction(VirtualMemoryAddress address)
{
  u32 instruction_bits;
  if (!CPU::SafeReadInstruction(address, &instruction_bits))
  {
    QtUtils::AsyncMessageBox(
      this, QMessageBox::Critical, windowTitle(),
      tr("Failed to read the instruction at 0x%1.").arg(static_cast<uint>(address), 8, 16, QChar('0')));
    return;
  }

  SmallString disassembly;
  CPU::DisassembleInstruction(&disassembly, address, instruction_bits);
  QString text = QtUtils::StringViewToQString(disassembly);
  for (;;)
  {
    bool accepted;
    text = QInputDialog::getText(
      this, tr("Patch Instruction"),
      tr("Enter replacement instruction for 0x%1:").arg(static_cast<uint>(address), 8, 16, QChar('0')),
      QLineEdit::Normal, text, &accepted);
    if (!accepted)
      return;

    const QByteArray text_utf8 = text.toUtf8();
    u32 replacement_bits;
    Error error;
    if (CPU::AssembleInstruction(&replacement_bits, address, std::string_view(text_utf8.constData(), text_utf8.size()),
                                 &error))
    {
      patchInstructions(address, address, replacement_bits);
      return;
    }

    QtUtils::MessageBoxCritical(this, tr("Invalid Instruction"), QtUtils::StringViewToQString(error.GetDescription()));
  }
}

void DebuggerWindow::patchInstructions(VirtualMemoryAddress start_address, VirtualMemoryAddress end_address, u32 bits)
{
  Host::RunOnCoreThread([win = QPointer(this), start_address, end_address, bits]() mutable {
    u32 success_count = 0;
    std::optional<VirtualMemoryAddress> first_failed_address;
    for (VirtualMemoryAddress address = start_address;; address += CPU::INSTRUCTION_SIZE)
    {
      if (CPU::SafeWriteMemoryWord(address, bits))
      {
        CPU::InvalidateICacheAt(address);
        success_count++;
      }
      else if (!first_failed_address.has_value())
      {
        first_failed_address = address;
      }

      if (address == end_address)
        break;
    }

    const u32 instruction_count = ((end_address - start_address) / CPU::INSTRUCTION_SIZE) + 1;
    Host::RunOnUIThread([win = std::move(win), start_address, success_count, instruction_count,
                         first_failed_address]() {
      if (!win)
        return;

      if (success_count > 0)
      {
        win->m_ui.codeView->refreshView();
        win->m_ui.memoryView->forceRefresh();
      }

      if (first_failed_address.has_value())
      {
        QtUtils::AsyncMessageBox(
          win, QMessageBox::Critical, win->windowTitle(),
          tr("Failed to write one or more patched instructions. Patched %1 of %2 instructions; the first failure was "
             "at 0x%3.")
            .arg(success_count)
            .arg(instruction_count)
            .arg(static_cast<uint>(first_failed_address.value()), 8, 16, QChar('0')));
        win->reportMessage(tr("Patched %1 of %2 selected instructions.").arg(success_count).arg(instruction_count));
      }
      else if (instruction_count == 1)
      {
        win->reportMessage(tr("Patched instruction at 0x%1.").arg(static_cast<uint>(start_address), 8, 16, QChar('0')));
      }
      else
      {
        win->reportMessage(tr("Patched %1 instructions.").arg(instruction_count));
      }
    });
  });
}

void DebuggerWindow::copySelectedCodeToClipboard()
{
  const std::optional<std::pair<VirtualMemoryAddress, VirtualMemoryAddress>> range =
    m_ui.codeView->getSelectedAddressRange();
  if (!range.has_value())
    return;

  Host::RunOnCoreThread([range = range.value()]() {
    if (!System::IsValid())
      return;

    SmallString text;
    u32 instruction_count = 0;
    for (VirtualMemoryAddress address = range.first;; address += CPU::INSTRUCTION_SIZE)
    {
      if (instruction_count > 0)
        text.append('\n');

      text.append_format("0x{:08X} ", address);
      if (u32 instruction_bits; CPU::SafeReadInstruction(address, &instruction_bits))
      {
        SmallString disassembly;
        CPU::DisassembleInstruction(&disassembly, address, instruction_bits);
        text.append(disassembly);
      }
      else
      {
        text.append("<invalid>");
      }

      instruction_count++;
      if (address == range.second)
        break;
    }

    Host::CopyTextToClipboard(text);
    Host::ReportDebuggerEvent(CPU::DebuggerEvent::Message,
                              TRANSLATE_PLURAL_SSTR("DebuggerWindow", "Copied %n instruction(s) to the clipboard.",
                                                    "CopyRange", static_cast<int>(instruction_count)));
  });
}

void DebuggerWindow::onMemorySearchTriggered()
{
  m_ui.memoryView->clearHighlightRange();

  const QString pattern_str = m_ui.memorySearchString->text();
  if (pattern_str.isEmpty())
    return;

  std::vector<u8> pattern;
  std::vector<u8> mask;
  u8 spattern = 0;
  u8 smask = 0;
  bool msb = false;

  pattern.reserve(static_cast<size_t>(pattern_str.length()) / 2);
  mask.reserve(static_cast<size_t>(pattern_str.length()) / 2);

  for (int i = 0; i < pattern_str.length(); i++)
  {
    const QChar ch = pattern_str[i];
    if (ch == ' ')
      continue;

    if (ch == '?')
    {
      spattern = (spattern << 4);
      smask = (smask << 4);
    }
    else if (ch.isDigit())
    {
      spattern = (spattern << 4) | static_cast<u8>(ch.digitValue());
      smask = (smask << 4) | 0xF;
    }
    else if (ch.unicode() >= 'a' && ch.unicode() <= 'f')
    {
      spattern = (spattern << 4) | (0xA + static_cast<u8>(ch.unicode() - 'a'));
      smask = (smask << 4) | 0xF;
    }
    else if (ch.unicode() >= 'A' && ch.unicode() <= 'F')
    {
      spattern = (spattern << 4) | (0xA + static_cast<u8>(ch.unicode() - 'A'));
      smask = (smask << 4) | 0xF;
    }
    else
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("Invalid search pattern. It should contain hex digits or question marks."));
      return;
    }

    if (msb)
    {
      pattern.push_back(spattern);
      mask.push_back(smask);
      spattern = 0;
      smask = 0;
    }

    msb = !msb;
  }

  if (msb)
  {
    // partial byte on the end
    spattern = (spattern << 4);
    smask = (smask << 4);
    pattern.push_back(spattern);
    mask.push_back(smask);
  }

  if (pattern.empty())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Invalid search pattern. It should contain hex digits or question marks."));
    return;
  }

  std::optional<PhysicalMemoryAddress> found_address =
    Bus::SearchMemory(m_next_memory_search_address, pattern.data(), mask.data(), static_cast<u32>(pattern.size()));
  bool wrapped_around = false;
  if (!found_address.has_value())
  {
    found_address = Bus::SearchMemory(0, pattern.data(), mask.data(), static_cast<u32>(pattern.size()));
    if (!found_address.has_value())
    {
      m_ui.statusbar->showMessage(tr("Pattern not found."));
      return;
    }

    wrapped_around = true;
  }

  m_next_memory_search_address = found_address.value() + 1;
  if (scrollToMemoryAddress(found_address.value()))
  {
    const size_t highlight_offset = found_address.value() - m_ui.memoryView->addressOffset();
    m_ui.memoryView->setHighlightRange(highlight_offset, highlight_offset + pattern.size());
  }

  if (wrapped_around)
  {
    m_ui.statusbar->showMessage(tr("Pattern found at 0x%1 (passed the end of memory).")
                                  .arg(static_cast<uint>(found_address.value()), 8, 16, static_cast<QChar>('0')));
  }
  else
  {
    m_ui.statusbar->showMessage(
      tr("Pattern found at 0x%1.").arg(static_cast<uint>(found_address.value()), 8, 16, static_cast<QChar>('0')));
  }
}

void DebuggerWindow::onMemorySearchStringChanged(const QString&)
{
  m_next_memory_search_address = 0;
}

void DebuggerWindow::onAutomaticSymbolsTriggered()
{
  m_symbol_source = SymbolSource::Automatic;
  saveGameSettings();
  loadSymbols(QtHost::GetCurrentGamePath(), QtHost::GetCurrentExeOverride());
}

void DebuggerWindow::onLoadSymbolsTriggered()
{
  const QString path = QFileDialog::getOpenFileName(this, tr("Load Symbols"), QString::fromStdString(m_symbol_path),
                                                    tr("Symbol Files (*.elf *.map);;All Files (*)"));
  if (path.isEmpty())
    return;

  if (Error error; !loadSymbolsFile(path.toStdString(), &error))
  {
    QtUtils::AsyncMessageBox(
      this, QMessageBox::Critical, windowTitle(),
      tr("Failed to load symbols: %1").arg(QtUtils::StringViewToQString(error.GetDescription())));
    return;
  }

  m_symbol_source = SymbolSource::Manual;
  saveGameSettings();
  updateSymbolUI();
}

void DebuggerWindow::onReloadSymbolsTriggered()
{
  loadSymbols(QtHost::GetCurrentGamePath(), QtHost::GetCurrentExeOverride());
}

void DebuggerWindow::onDisableSymbolsTriggered()
{
  m_symbol_source = SymbolSource::Disabled;
  m_symbol_path.clear();
  saveGameSettings();
  loadSymbols({}, {});
}

void DebuggerWindow::closeEvent(QCloseEvent* event)
{
  g_core_thread->disconnect(this);
  Host::RunOnCoreThread([]() { CPU::ClearBreakpoints(true, false); });
  saveWindowState();
  saveGameSettings();
  QMainWindow::closeEvent(event);
  emit closed();
}

void DebuggerWindow::saveWindowState()
{
  QtUtils::SaveWindowGeometry(this, false);

  const QByteArray state = QMainWindow::saveState().toBase64();
  Core::SetBaseStringSettingValue(Settings::UI_SECTION_NAME, WINDOW_STATE_KEY, state.constData());
  Host::CommitBaseSettingChanges();
}

void DebuggerWindow::restoreWindowState()
{
  // NOTE: Geometry restored in QtUtils::ShowOrRaiseWindow().
  const std::string state = Core::GetBaseStringSettingValue(Settings::UI_SECTION_NAME, WINDOW_STATE_KEY);
  if (!state.empty())
    QMainWindow::restoreState(QByteArray::fromBase64(QByteArray::fromStdString(state)));
}

void DebuggerWindow::resetLayout()
{
  // Matches the placement in the .ui file.
  for (QDockWidget* dock :
       {m_ui.dockWidgetDisassembly, m_ui.dockWidgetRegisters, m_ui.dockWidgetMemory, m_ui.dockWidgetBreakpoints,
        m_ui.dockWidgetStack, m_ui.dockWidgetThreads, m_ui.dockWidgetCallStack})
  {
    dock->setFloating(false);
    addDockWidget((dock == m_ui.dockWidgetDisassembly || dock == m_ui.dockWidgetRegisters) ? Qt::TopDockWidgetArea :
                                                                                             Qt::BottomDockWidgetArea,
                  dock);
    dock->show();
  }

  // +----------------+--------------------------------+----------------+
  // | Memory         | Call Stack/Breakpoints/Threads | Stack          |
  // +----------------+--------------------------------+----------------+
  splitDockWidget(m_ui.dockWidgetMemory, m_ui.dockWidgetCallStack, Qt::Horizontal);
  splitDockWidget(m_ui.dockWidgetCallStack, m_ui.dockWidgetStack, Qt::Horizontal);
  tabifyDockWidget(m_ui.dockWidgetCallStack, m_ui.dockWidgetBreakpoints);
  tabifyDockWidget(m_ui.dockWidgetBreakpoints, m_ui.dockWidgetThreads);
  m_ui.dockWidgetCallStack->raise();
}

void DebuggerWindow::setupAdditionalUi()
{
  const QFont& fixed_font = QtHost::GetFixedFont();
  m_ui.codeView->setFont(fixed_font);
  m_ui.codeView->updateRowHeight();
  m_ui.registerView->setFont(fixed_font);
  m_ui.memoryView->setFont(fixed_font);
  m_ui.stackView->setFont(fixed_font);
  m_ui.callStackView->setFont(fixed_font);
  m_ui.threadsView->setFont(fixed_font);

  m_ui.codeView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.breakpointsWidget->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.callStackView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.registerView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.stackView->setContextMenuPolicy(Qt::CustomContextMenu);

  resetLayout();

  for (const auto& [dock, icon] : {
         std::pair<QDockWidget*, const char*>{m_ui.dockWidgetDisassembly, "code-line"},
         {m_ui.dockWidgetRegisters, "cpu-line"},
         {m_ui.dockWidgetMemory, "ram-2-line"},
         {m_ui.dockWidgetBreakpoints, "debug-toggle-breakpoint"},
         {m_ui.dockWidgetThreads, "git-branch-line"},
         {m_ui.dockWidgetCallStack, "function-line"},
         {m_ui.dockWidgetStack, "stack-line"},
       })
  {
    QAction* const action = dock->toggleViewAction();
    action->setIcon(QIcon(u":/icons/monochrome/svg/%1.svg"_s.arg(QLatin1StringView(icon))));
    m_ui.menuWindow->addAction(action);
  }
  m_ui.menuWindow->addSeparator();
  m_ui.menuWindow->addAction(QIcon(u":/icons/monochrome/svg/restart-line.svg"_s), tr("&Reset Layout"), this,
                             &DebuggerWindow::resetLayout);

#ifdef __APPLE__
  QtUtils::SetIsMaskForMonochromeMenuBarActionIcons(menuBar());
#endif
}

void DebuggerWindow::connectSignals()
{
  connect(g_core_thread, &CoreThread::systemPaused, this, &DebuggerWindow::onSystemPaused);
  connect(g_core_thread, &CoreThread::systemResumed, this, &DebuggerWindow::onSystemResumed);
  connect(g_core_thread, &CoreThread::systemStarted, this, &DebuggerWindow::onSystemStarted);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &DebuggerWindow::onSystemDestroyed);
  connect(g_core_thread, &CoreThread::systemGameChanged, this, &DebuggerWindow::onSystemGameChanged);

  connect(m_ui.actionPause, &QAction::triggered, this, &DebuggerWindow::onPauseActionTriggered);
  connect(m_ui.actionRunToCursor, &QAction::triggered, this, &DebuggerWindow::onRunToCursorTriggered);
  connect(m_ui.actionGoToPC, &QAction::triggered, this, &DebuggerWindow::onGoToPCTriggered);
  connect(m_ui.actionGoToAddress, &QAction::triggered, this, &DebuggerWindow::onGoToAddressTriggered);
  connect(m_ui.actionDumpAddress, &QAction::triggered, this, &DebuggerWindow::onDumpAddressTriggered);
  connect(m_ui.actionTrace, &QAction::triggered, this, &DebuggerWindow::onTraceTriggered);
  connect(m_ui.actionStepInto, &QAction::triggered, this, &DebuggerWindow::onStepIntoActionTriggered);
  connect(m_ui.actionStepOver, &QAction::triggered, this, &DebuggerWindow::onStepOverActionTriggered);
  connect(m_ui.actionStepOut, &QAction::triggered, this, &DebuggerWindow::onStepOutActionTriggered);
  connect(m_ui.actionAddBreakpoint, &QAction::triggered, this, &DebuggerWindow::onAddBreakpointTriggered);
  connect(m_ui.actionToggleBreakpoint, &QAction::triggered, this, &DebuggerWindow::onToggleBreakpointTriggered);
  connect(m_ui.actionClearBreakpoints, &QAction::triggered, this, &DebuggerWindow::onClearBreakpointsTriggered);
  connect(m_ui.actionClose, &QAction::triggered, this, &DebuggerWindow::close);
  connect(m_ui.actionAutomaticSymbols, &QAction::triggered, this, &DebuggerWindow::onAutomaticSymbolsTriggered);
  connect(m_ui.actionLoadSymbols, &QAction::triggered, this, &DebuggerWindow::onLoadSymbolsTriggered);
  connect(m_ui.actionReloadSymbols, &QAction::triggered, this, &DebuggerWindow::onReloadSymbolsTriggered);
  connect(m_ui.actionDisableSymbols, &QAction::triggered, this, &DebuggerWindow::onDisableSymbolsTriggered);
  connect(m_ui.codeView, &DebuggerCodeView::addressActivated, this, &DebuggerWindow::onCodeViewAddressActivated);
  connect(m_ui.codeView, &DebuggerCodeView::toggleBreakpointActivated, this,
          &DebuggerWindow::onCodeViewToggleBreakpointActivated);
  connect(m_ui.codeView, &DebuggerCodeView::commentActivated, this, &DebuggerWindow::onCodeViewCommentActivated);
  connect(m_ui.codeView, &DebuggerCodeView::copyActivated, this, &DebuggerWindow::copySelectedCodeToClipboard);
  connect(m_ui.codeView, &DebuggerCodeView::customContextMenuRequested, this,
          &DebuggerWindow::onCodeViewContextMenuRequested);
  connect(m_ui.callStackView, &QTreeView::doubleClicked, this, &DebuggerWindow::onCallStackItemDoubleClicked);
  connect(m_ui.callStackView, &QWidget::customContextMenuRequested, this,
          &DebuggerWindow::onCallStackContextMenuRequested);
  connect(m_ui.stackView, &QTreeView::doubleClicked, this, &DebuggerWindow::onStackItemDoubleClicked);
  connect(m_ui.stackView, &QTreeView::customContextMenuRequested, this, &DebuggerWindow::onStackContextMenuRequested);
  connect(m_ui.threadsView, &QTreeView::doubleClicked, this, &DebuggerWindow::onThreadItemDoubleClicked);
  connect(m_ui.registerView, &QTreeView::doubleClicked, this, &DebuggerWindow::onRegisterItemDoubleClicked);
  connect(m_ui.registerView, &QTreeView::customContextMenuRequested, this,
          &DebuggerWindow::onRegisterContextMenuRequested);
  connect(m_ui.breakpointsWidget, &QTreeWidget::customContextMenuRequested, this,
          &DebuggerWindow::onBreakpointListContextMenuRequested);
  connect(m_ui.breakpointsWidget, &QTreeWidget::itemChanged, this, &DebuggerWindow::onBreakpointListItemChanged);

  connect(m_ui.memoryRegionRAM, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::RAM); });
  connect(m_ui.memoryRegionEXP1, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::EXP1); });
  connect(m_ui.memoryRegionScratchpad, &QRadioButton::clicked,
          [this]() { setMemoryViewRegion(Bus::MemoryRegion::Scratchpad); });
  connect(m_ui.memoryRegionBIOS, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::BIOS); });
  connect(m_ui.memoryRegionVRAM, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::VRAM); });
  connect(m_ui.memoryRegionSPURAM, &QRadioButton::clicked,
          [this]() { setMemoryViewRegion(Bus::MemoryRegion::SPURAM); });

  connect(m_ui.memorySearch, &QPushButton::clicked, this, &DebuggerWindow::onMemorySearchTriggered);
  connect(m_ui.memorySearchString, &QLineEdit::textChanged, this, &DebuggerWindow::onMemorySearchStringChanged);

  connect(&m_refresh_timer, &QTimer::timeout, this, &DebuggerWindow::timerRefresh);
  m_refresh_timer.setInterval(TIMER_REFRESH_INTERVAL_MS);
}

void DebuggerWindow::createModels()
{
  m_registers_model = new DebuggerRegistersModel(this);
  m_ui.registerView->setModel(m_registers_model);
  // m_ui->registerView->resizeRowsToContents();

  m_stack_model = new DebuggerStackModel(this);
  m_ui.stackView->setModel(m_stack_model);

  m_call_stack_model = new DebuggerCallStackModel(&m_symbols, this);
  m_ui.callStackView->setModel(m_call_stack_model);
  QtUtils::SetColumnWidthsForTreeView(m_ui.callStackView, {-1, 100});

  m_threads_model = new DebuggerThreadsModel(this);
  m_ui.threadsView->setModel(m_threads_model);
  QtUtils::SetColumnWidthsForTreeView(m_ui.threadsView, {-1, 100});

  m_ui.breakpointsWidget->setColumnWidth(0, 50);
  m_ui.breakpointsWidget->setColumnWidth(1, 80);
  m_ui.breakpointsWidget->setColumnWidth(2, 50);
  m_ui.breakpointsWidget->setColumnWidth(3, 40);
  m_ui.breakpointsWidget->setRootIsDecorated(false);
}

void DebuggerWindow::setUIEnabled(bool enabled, bool allow_pause)
{
  const bool read_only_views = (enabled || allow_pause);

  m_ui.actionPause->setEnabled(allow_pause);
  m_ui.menuSymbols->setEnabled(allow_pause);

  // Disable all UI elements that depend on execution state
  m_ui.codeView->setEnabled(read_only_views);
  m_ui.registerView->setEnabled(read_only_views);
  m_ui.stackView->setEnabled(read_only_views);
  m_ui.callStackView->setEnabled(read_only_views);
  m_ui.threadsView->setEnabled(read_only_views);
  m_ui.memoryView->setEnabled(read_only_views);
  m_ui.actionRunToCursor->setEnabled(enabled);
  m_ui.actionAddBreakpoint->setEnabled(enabled);
  m_ui.actionToggleBreakpoint->setEnabled(enabled);
  m_ui.actionClearBreakpoints->setEnabled(enabled);
  m_ui.actionDumpAddress->setEnabled(read_only_views);
  m_ui.actionStepInto->setEnabled(enabled);
  m_ui.actionStepOver->setEnabled(enabled);
  m_ui.actionStepOut->setEnabled(enabled);
  m_ui.actionGoToAddress->setEnabled(enabled);
  m_ui.actionGoToPC->setEnabled(enabled);
  m_ui.actionTrace->setEnabled(enabled);
  m_ui.memoryRegionRAM->setEnabled(read_only_views);
  m_ui.memoryRegionEXP1->setEnabled(read_only_views);
  m_ui.memoryRegionScratchpad->setEnabled(read_only_views);
  m_ui.memoryRegionBIOS->setEnabled(read_only_views);
  m_ui.memorySearch->setEnabled(read_only_views);
  m_ui.memorySearchString->setEnabled(read_only_views);

  // Partial/timer refreshes only active when not paused.
  const bool timer_active = (!enabled && allow_pause);
  if (m_refresh_timer.isActive() != timer_active)
    timer_active ? m_refresh_timer.start() : m_refresh_timer.stop();
}

void DebuggerWindow::saveCurrentState()
{
  m_registers_model->saveCurrentValues();
  m_ui.memoryView->saveCurrentData();
}

void DebuggerWindow::setMemoryViewRegion(Bus::MemoryRegion region)
{
  if (m_active_memory_region == region)
    return;

  m_active_memory_region = region;

  static constexpr auto edit_ram_callback = [](size_t offset, size_t count) {
    // shouldn't happen
    if (offset >= g_bus.ram_size)
      return;

    const u32 start_page = static_cast<u32>(offset) >> HOST_PAGE_SHIFT;
    const u32 end_page = static_cast<u32>(offset + count - 1) >> HOST_PAGE_SHIFT;
    Host::RunOnCoreThread([start_page, end_page]() {
      for (u32 i = start_page; i <= end_page; i++)
      {
        if (g_bus.ram_code_bits[i])
          CPU::CodeCache::InvalidateBlocksWithPageIndex(i);
      }
    });
  };

  const PhysicalMemoryAddress start = Bus::GetMemoryRegionStart(region);
  const PhysicalMemoryAddress end = Bus::GetMemoryRegionEnd(region);
  void* const mem_ptr = Bus::GetMemoryRegionPointer(region);
  const bool mem_writable = Bus::IsMemoryRegionWritable(region);
  const MemoryViewWidget::EditCallback edit_callback =
    ((region == Bus::MemoryRegion::RAM) ? static_cast<MemoryViewWidget::EditCallback>(edit_ram_callback) : nullptr);
  m_ui.memoryView->setData(start, mem_ptr, end - start, mem_writable, edit_callback);

  m_ui.memoryRegionRAM->setChecked(region == Bus::MemoryRegion::RAM);
  m_ui.memoryRegionEXP1->setChecked(region == Bus::MemoryRegion::EXP1);
  m_ui.memoryRegionScratchpad->setChecked(region == Bus::MemoryRegion::Scratchpad);
  m_ui.memoryRegionBIOS->setChecked(region == Bus::MemoryRegion::BIOS);
  m_ui.memoryRegionVRAM->setChecked(region == Bus::MemoryRegion::VRAM);
  m_ui.memoryRegionSPURAM->setChecked(region == Bus::MemoryRegion::SPURAM);

  m_ui.memoryView->repaint();
}

void DebuggerWindow::toggleBreakpoint(VirtualMemoryAddress address)
{
  Host::RunOnCoreThread([win = QPointer(this), address]() mutable {
    const bool new_bp_state = !CPU::HasBreakpointAtAddress(CPU::BreakpointType::Execute, address);
    if (new_bp_state)
    {
      if (!CPU::AddBreakpoint(CPU::BreakpointType::Execute, address, false))
        return;
    }
    else
    {
      if (!CPU::RemoveBreakpoint(CPU::BreakpointType::Execute, address))
        return;
    }

    Host::RunOnUIThread([win = std::move(win), bps = CPU::CopyBreakpointList()]() {
      if (!win)
        return;

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::clearBreakpoints()
{
  m_ui.codeView->clearBreakpoints();
  refreshBreakpointList(CPU::BreakpointList());
  Host::RunOnCoreThread([]() { CPU::ClearBreakpoints(false, false); });
}

bool DebuggerWindow::tryFollowLoadStore(VirtualMemoryAddress address)
{
  CPU::Instruction inst;
  if (!CPU::SafeReadInstruction(address, &inst.bits))
    return false;

  const std::optional<VirtualMemoryAddress> ea = GetLoadStoreEffectiveAddress(inst, &CPU::g_state.regs);
  if (!ea.has_value())
    return false;

  scrollToMemoryAddress(ea.value());
  return true;
}

bool DebuggerWindow::scrollToMemoryAddress(VirtualMemoryAddress address)
{
  // Keep the existing region if we're viewing VRAM/SPU RAM.
  if (m_ui.memoryRegionVRAM->isChecked() || m_ui.memoryRegionSPURAM->isChecked())
  {
    if (address >= m_ui.memoryView->dataSize())
      return false;

    m_ui.memoryView->scrollToOffset(address);
    return true;
  }

  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  std::optional<Bus::MemoryRegion> region = Bus::GetMemoryRegionForAddress(phys_address);
  if (!region.has_value())
    return false;

  setMemoryViewRegion(region.value());

  // Mirrors are displayed at their unmirrored address.
  const PhysicalMemoryAddress offset = (region.value() == Bus::MemoryRegion::RAM) ?
                                         (phys_address & g_bus.ram_mask) :
                                         (phys_address - Bus::GetMemoryRegionStart(region.value()));
  m_ui.memoryView->scrollToOffset(offset);
  return true;
}

bool DebuggerWindow::scrollToStackAddress(VirtualMemoryAddress address)
{
  const QModelIndex index = m_stack_model->getIndexForAddress(address);
  if (!index.isValid())
    return false;

  m_ui.stackView->scrollTo(index, QAbstractItemView::PositionAtTop);
  return true;
}

void DebuggerWindow::refreshBreakpointList()
{
  Host::RunOnCoreThread([win = QPointer(this)]() mutable {
    Host::RunOnUIThread([win = std::move(win), bps = CPU::CopyBreakpointList()]() {
      if (!win)
        return;

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::refreshBreakpointList(const CPU::BreakpointList& bps)
{
  while (m_ui.breakpointsWidget->topLevelItemCount() > 0)
    delete m_ui.breakpointsWidget->takeTopLevelItem(0);

  for (const CPU::Breakpoint& bp : bps)
  {
    QTreeWidgetItem* item = new QTreeWidgetItem();
    item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
    item->setCheckState(0, bp.enabled ? Qt::Checked : Qt::Unchecked);
    item->setText(0, QString::asprintf("%u", bp.number));
    item->setText(1, QString::asprintf("0x%08X", bp.address));
    item->setText(2, QString::fromUtf8(CPU::GetBreakpointTypeDisplayName(bp.type)));
    item->setText(3, QString::asprintf("%u", bp.hit_count));
    item->setData(0, Qt::UserRole, bp.number);
    item->setData(1, Qt::UserRole, QVariant(static_cast<uint>(bp.address)));
    item->setData(2, Qt::UserRole, QVariant(static_cast<uint>(bp.type)));
    m_ui.breakpointsWidget->addTopLevelItem(item);
  }

  m_ui.codeView->updateBreakpointList(bps);
}

void DebuggerWindow::addBreakpoint(CPU::BreakpointType type, u32 address)
{
  Host::RunOnCoreThread([win = QPointer(this), address, type]() mutable {
    const bool result = CPU::AddBreakpoint(type, address);
    Host::RunOnUIThread([win = std::move(win), bps = CPU::CopyBreakpointList(), result]() {
      if (!win)
        return;

      if (!result)
      {
        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, win->windowTitle(),
                                 tr("Failed to add breakpoint. A breakpoint may already exist at this address."));
        return;
      }

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::removeBreakpoint(CPU::BreakpointType type, u32 address)
{
  Host::RunOnCoreThread([win = QPointer(this), address, type]() mutable {
    const bool result = CPU::RemoveBreakpoint(type, address);
    Host::RunOnUIThread([win = std::move(win), bps = CPU::CopyBreakpointList(), result]() {
      if (!win)
        return;

      if (!result)
      {
        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, win->windowTitle(),
                                 tr("Failed to remove breakpoint. This breakpoint may not exist."));
        return;
      }

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::updateBreakpointHitCounts(const CPU::BreakpointList& bps)
{
  for (size_t i = 0; i < bps.size(); i++)
  {
    const CPU::Breakpoint& bp = bps[i];
    QTreeWidgetItem* const item = m_ui.breakpointsWidget->topLevelItem(static_cast<int>(i));
    if (!item)
      continue;

    item->setText(3, QString::asprintf("%u", bp.hit_count));
  }
}

void Host::ReportDebuggerEvent(CPU::DebuggerEvent event, std::string_view message)
{
  if (event == CPU::DebuggerEvent::Message)
  {
    if (message.empty())
      return;

    INFO_LOG("Debugger message: {}", message);
    Host::RunOnUIThread([message = QtUtils::StringViewToQString(message)]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->reportMessage(message);
    });
  }
  else if (event == CPU::DebuggerEvent::BreakpointHit)
  {
    Host::RunOnUIThread([bps = CPU::CopyBreakpointList(), message = QtUtils::StringViewToQString(message)]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->updateBreakpointHitCounts(bps);

      if (!message.isEmpty())
        win->reportMessage(message);
    });
  }
}

void DebuggerWindow::loadGameSettings(bool clear_existing)
{
  // can't have breakpoints without serial
  if (m_game_serial.isEmpty())
  {
    saveGameSettings();
    m_settings.reset();
    m_symbol_source = SymbolSource::Automatic;
    m_symbol_path.clear();

    if (!clear_existing)
      return;

    m_ui.codeView->clearBreakpoints();
    refreshBreakpointList(CPU::BreakpointList());
    Host::RunOnCoreThread([]() { CPU::ClearBreakpoints(false, false); });
    return;
  }

  m_symbol_source = SymbolSource::Automatic;
  m_symbol_path.clear();
  m_settings = std::make_unique<INISettingsInterface>(
    Path::Combine(EmuFolders::GameSettings, fmt::format("{}.debugger.ini", m_game_serial.toStdString())));
  if (Error error; FileSystem::FileExists(m_settings->GetPath().c_str()))
  {
    INFO_LOG("Loading debugger settings from {}", Path::GetFileName(m_settings->GetPath()));
    if (!m_settings->Load(&error))
    {
      ERROR_LOG("Failed to load debugger settings from '{}': {}", Path::GetFileName(m_settings->GetPath()),
                error.GetDescription());
      QtUtils::AsyncMessageBox(
        this, QMessageBox::Critical, windowTitle(),
        u"Failed to load debugger settings: %1"_s.arg(QtUtils::StringViewToQStringView(error.GetDescription())));
    }
  }

  const std::string symbol_source = m_settings->GetStringValue("Symbols", "Mode");
  if (symbol_source == "Manual")
  {
    m_symbol_source = SymbolSource::Manual;
    m_symbol_path = m_settings->GetStringValue("Symbols", "Path");
  }
  else if (symbol_source == "Disabled")
  {
    m_symbol_source = SymbolSource::Disabled;
  }

  using QueuedBreakpoint = std::tuple<CPU::BreakpointType, VirtualMemoryAddress, bool>;
  std::vector<QueuedBreakpoint> queued_bps;

  for (const auto& [type_name, value] : m_settings->GetKeyValueList(BREAKPOINTS_SECTION))
  {
    const std::optional<CPU::BreakpointType> type = CPU::ParseBreakpointTypeName(type_name);
    const std::vector<std::string_view> parts = StringUtil::SplitString(value, ',', false);
    const std::optional<u32> address =
      (parts.size() == 2) ? StringUtil::FromCharsWithOptionalBase<u32>(parts[0]) : std::nullopt;
    const std::optional<bool> enabled = (parts.size() == 2) ? StringUtil::FromChars<bool>(parts[1]) : std::nullopt;
    if (!type.has_value() || !address.has_value() || !enabled.has_value())
    {
      WARNING_LOG("Ignoring invalid debugger breakpoint '{} = {}'.", type_name, value);
      continue;
    }

    const QueuedBreakpoint bp = std::make_tuple(type.value(), address.value(), enabled.value());
    if (std::ranges::find(queued_bps, bp) != queued_bps.end())
    {
      WARNING_LOG("Ignoring duplicate debugger breakpoint '{} = {}'.", type_name, value);
      continue;
    }

    queued_bps.push_back(bp);
  }

  if (!queued_bps.empty())
    reportMessage(tr("Loaded %n saved breakpoint(s).", nullptr, static_cast<int>(queued_bps.size())));

  Host::RunOnCoreThread([win = QPointer<DebuggerWindow>(this), serial = m_game_serial, clear_existing,
                         queued_bps = std::move(queued_bps)]() mutable {
    if (QtUtils::StringViewToQStringView(System::GetGameSerial()) != serial)
      return;

    if (clear_existing)
      CPU::ClearBreakpoints(false, false);

    for (const auto& [type, address, enabled] : queued_bps)
      CPU::AddBreakpoint(type, address, false, enabled);

    Host::RunOnUIThread([win = std::move(win), serial = std::move(serial), bps = CPU::CopyBreakpointList()]() {
      if (win && win->m_game_serial == serial)
        win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::saveGameSettings()
{
  if (!m_settings)
    return;

  if (m_symbol_source == SymbolSource::Automatic)
  {
    m_settings->ClearSection("Symbols");
  }
  else
  {
    m_settings->SetStringValue("Symbols", "Mode", (m_symbol_source == SymbolSource::Manual) ? "Manual" : "Disabled");
    if (m_symbol_source == SymbolSource::Manual)
      m_settings->SetStringValue("Symbols", "Path", m_symbol_path);
    else
      m_settings->DeleteValue("Symbols", "Path");
  }

  // update the breakpoint list, we can yoink it back from the UI to avoid storing it again
  if (const int count = m_ui.breakpointsWidget->topLevelItemCount(); count > 0)
  {
    INISettingsInterface::KeyValueList entries;
    entries.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; i++)
    {
      const QTreeWidgetItem* const item = m_ui.breakpointsWidget->topLevelItem(i);
      bool address_valid, type_valid;
      const u32 address = item->data(1, Qt::UserRole).toUInt(&address_valid);
      const CPU::BreakpointType type =
        static_cast<CPU::BreakpointType>(item->data(2, Qt::UserRole).toUInt(&type_valid));
      if (!address_valid || !type_valid)
        continue;

      const bool enabled = (item->checkState(0) == Qt::Checked);
      entries.emplace_back(CPU::GetBreakpointTypeName(type), fmt::format("0x{:08X},{}", address, enabled));
    }

    // assumes it won't set dirty if it is unchanged
    m_settings->SetKeyValueList(BREAKPOINTS_SECTION, entries);
  }
  else
  {
    m_settings->ClearSection(BREAKPOINTS_SECTION);
  }

  // don't save if unchanged
  m_settings->RemoveEmptySections();
  if (!m_settings->IsDirty())
    return;

  if (m_settings->IsEmpty())
  {
    INFO_LOG("Removing empty debugger settings {}", Path::GetFileName(m_settings->GetPath()));
    if (FileSystem::FileExists(m_settings->GetPath().c_str()))
    {
      if (Error error; !FileSystem::DeleteFile(m_settings->GetPath().c_str(), &error))
      {
        ERROR_LOG("Failed to delete debugger settings '{}': {}", Path::GetFileName(m_settings->GetPath()),
                  error.GetDescription());
        QtUtils::AsyncMessageBox(
          this, QMessageBox::Critical, windowTitle(),
          u"Failed to delete debugger settings: %1"_s.arg(QtUtils::StringViewToQStringView(error.GetDescription())));
      }
    }
  }
  else if (Error error; !m_settings->Save(&error))
  {
    ERROR_LOG("Failed to save debugger settings to '{}': {}", Path::GetFileName(m_settings->GetPath()),
              error.GetDescription());
    QtUtils::AsyncMessageBox(
      this, QMessageBox::Critical, windowTitle(),
      u"Failed to save debugger settings: %1"_s.arg(QtUtils::StringViewToQStringView(error.GetDescription())));
  }
}
