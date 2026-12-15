// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "aboutdialog.h"
#include "qtutils.h"

#include "core/settings.h"

#include "common/file_system.h"
#include "common/path.h"

#include "scmversion/scmversion.h"

#include <QtCore/QBasicTimer>
#include <QtCore/QElapsedTimer>
#include <QtCore/QString>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QMouseEvent>
#include <QtGui/QPainter>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QStyle>
#include <QtWidgets/QTextBrowser>

#include <algorithm>
#include <cmath>
#include <numbers>

#include "moc_aboutdialog.cpp"

namespace {
class AnimatedDuck final : public QWidget
{
public:
  explicit AnimatedDuck(QWidget* parent) : QWidget(parent)
  {
    setMaximumSize(260, 260);
    setCursor(Qt::PointingHandCursor);
  }

  QSize sizeHint() const override { return maximumSize(); }

protected:
  void showEvent(QShowEvent*) override
  {
    m_walk.start();
    m_timer.start(33, this);
  }

  void hideEvent(QHideEvent*) override { m_timer.stop(); }

  void timerEvent(QTimerEvent*) override { update(); }

  void mousePressEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::LeftButton)
      m_jump.start();
    else
      QWidget::mousePressEvent(event);
  }

  void paintEvent(QPaintEvent*) override
  {
    const qint64 ms = m_walk.elapsed();
    const double phase = (ms % 1000) * (2.0 * std::numbers::pi / 1000.0);
    const double jump = m_jump.isValid() ? std::min(m_jump.elapsed() / 500.0, 1.0) : 1.0;
    const double hop = 4.0 * jump * (1.0 - jump);
    const double step = std::sin(phase) * (1.0 - hop);
    const double stride = -23.0 * std::cos(phase) * (1.0 - hop);
    const double bob = 8.0 * step * step;
    const double blink = std::min(1.0, std::abs((ms % 3700) - 1850) / 85.0);

    // Draw in the original 498x498 logo coordinates, leaving room for the hop.
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    const double scale = std::min(width(), height()) / 566.0;
    p.translate(width() * 0.5, height() * 0.5);
    p.scale(scale, scale);
    p.translate(-249, -234);

    const auto face = [&p](QRgb color, std::initializer_list<QPointF> points) {
      p.setBrush(QColor::fromRgb(color));
      p.drawConvexPolygon(points.begin(), static_cast<int>(points.size()));
    };

    p.setOpacity(0.32 - 0.14 * hop);
    face(palette().windowText().color().rgb(), {{157, 465}, {268, 400}, {324, 433}, {213, 498}});
    p.setOpacity(1.0);
    p.translate(0, -34 * hop);

    // Each foot travels along the ground plane and lifts on its forward swing.
    const auto foot = [&](double x, double y, double direction) {
      p.save();
      p.translate(x + direction * stride, y + direction * stride * 0.57 - 26 * std::max(0.0, direction * step));
      face(0xba2c00, {{0, -117}, {56, -117}, {56, 0}, {0, -33}});
      face(0xe23a05, {{0, -117}, {28, -117}, {0, -65}});
      face(0xff4200, {{28, -117}, {56, -117}, {56, -65}, {28, -49}});
      face(0xba2c00, {{56, -33}, {84, -49}, {84, -16}, {56, 0}});
      face(0xe23a05, {{56, -33}, {84, -49}, {84, -28}, {56, -12}});
      face(0xe23a05, {{0, -45}, {56, -12}, {56, 0}, {0, -33}});
      face(0xff6700, {{28, -49}, {56, -65}, {84, -49}, {56, -33}});
      p.restore();
    };
    foot(240, 449, -1);
    foot(157, 498, 1);

    // Body and tail.
    p.translate(0, -bob);
    p.shear(0.025 * step, 0);
    p.translate(-7 * step, 0);
    face(0xffb000, {{49, 144}, {201, 57}, {354, 144}, {354, 329}, {202, 416}, {49, 329}});
    face(0xffc200, {{49, 144}, {201, 57}, {354, 144}});
    face(0xffce00, {{202, 416}, {354, 157}, {354, 329}});
    face(0xff6700, {{49, 144}, {202, 232}, {202, 416}, {49, 329}});
    face(0xdd5e00, {{49, 144}, {202, 232}, {202, 416}});

    face(0xffb000, {{57, 42}, {101, 17}, {144, 42}, {144, 94}, {101, 119}, {57, 94}});
    face(0xffc200, {{57, 42}, {101, 17}, {144, 42}});
    face(0xffce00, {{101, 119}, {144, 42}, {144, 94}});
    face(0xff6700, {{57, 42}, {101, 119}, {57, 94}});
    face(0xdd5e00, {{57, 42}, {101, 67}, {101, 119}});

    // Head and eyes.
    p.translate(0, 4 * std::sin(2 * phase) - 5 * hop);
    face(0xffb000, {{166, 68}, {283, 0}, {400, 68}, {400, 211}, {283, 279}, {166, 211}});
    face(0xffc200, {{166, 68}, {283, 0}, {400, 68}});
    face(0xff9d00, {{283, 136}, {400, 68}, {283, 279}});
    face(0xff6700, {{166, 68}, {283, 136}, {283, 279}, {166, 211}});
    face(0xdd5e00, {{166, 68}, {283, 136}, {283, 279}});
    for (const QPointF eye : {QPointF(298, 198), QPointF(358, 163)})
    {
      p.save();
      p.translate(eye);
      p.shear(0, -0.58);
      p.scale(1, std::max(0.1, blink));
      face(0x333232, {{0, -14.5}, {25, -14.5}, {25, 14.5}, {0, 14.5}});
      face(0x070606, {{0, -14.5}, {25, -14.5}, {0, 14.5}});
      p.restore();
    }

    // Open the bill around its hinge during the hop.
    const double gap = 32 * hop;
    face(0x612000, {{310, 223}, {448, 223}, {448, 223 + gap}, {379, 263 + gap}});
    face(0xba2c00, {{310, 223}, {379, 263 + gap}, {379, 290 + gap}, {310, 250}});
    face(0xff8b00, {{379, 263 + gap}, {448, 223 + gap}, {448, 250 + gap}, {379, 290 + gap}});
    face(0xff6700, {{379, 263 + gap}, {448, 223 + gap}, {379, 290 + gap}});
    face(0xff6700, {{310, 223}, {379, 183}, {448, 223}, {379, 263}});
    face(0xff4200, {{310, 223}, {448, 223}, {379, 263}});
  }

private:
  QBasicTimer m_timer;
  QElapsedTimer m_walk;
  QElapsedTimer m_jump;
};
} // namespace

AboutDialog::AboutDialog(QWidget* parent /* = nullptr */) : QDialog(parent)
{
  m_ui.setupUi(this);
  m_ui.gridLayout->addWidget(new AnimatedDuck(this), 0, 0);
  m_ui.gridLayout->setAlignment(m_ui.textLayout, Qt::AlignVCenter);
  setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);

  QFont title_font(m_ui.title->font());
  title_font.setPixelSize(24);
  title_font.setWeight(QFont::DemiBold);
  m_ui.title->setFont(title_font);

  m_ui.scmversion->setText(tr("%1 (%2)").arg(QLatin1StringView(g_scm_tag_str), QLatin1StringView(g_scm_branch_str)));
  m_ui.scmversion->setForegroundRole(QPalette::PlaceholderText);
  m_ui.copyVersion->setFixedWidth(m_ui.copyVersion->sizeHint().height());
  m_ui.copyVersion->setAccessibleName(m_ui.copyVersion->toolTip());
  connect(m_ui.copyVersion, &QPushButton::clicked, this,
          [this]() { QGuiApplication::clipboard()->setText(m_ui.scmversion->text()); });

  m_ui.description->setText(
    QStringLiteral("<p>%1</p><p>Connor McLaughlin &lt;stenzek@gmail.com&gt;<br>"
                   "<a href=\"https://github.com/stenzek/duckstation/blob/master/CONTRIBUTORS.md\">"
                   "<span style=\"text-decoration: none;\">%2</span></a></p>")
      .arg(tr("DuckStation is a free simulator/emulator of the Sony PlayStation<span "
              "style=\"vertical-align:super;\">TM</span> console, focusing on playability, "
              "speed, and long-term maintainability."),
           tr("and other contributors").toHtmlEscaped()));

  connect(m_ui.github, &QPushButton::clicked, this,
          [this]() { QtUtils::OpenURL(this, "https://github.com/stenzek/duckstation/"); });
  connect(m_ui.discord, &QPushButton::clicked, this,
          [this]() { QtUtils::OpenURL(this, "https://www.duckstation.org/discord.html"); });

  connect(m_ui.license, &QPushButton::clicked, this,
          [this]() { QtUtils::OpenURL(this, "https://github.com/stenzek/duckstation/blob/master/LICENSE"); });
  connect(m_ui.notices, &QPushButton::clicked, this, [this]() { openThirdPartyNotices(this); });
  connect(m_ui.credit, &QPushButton::clicked, this,
          [this]() { QtUtils::OpenURL(this, "https://icons8.com/icon/74847/platforms.undefined.short-title"); });

  m_ui.ok->setIcon(style()->standardIcon(QStyle::SP_DialogOkButton));
  m_ui.ok->setFocus();
  connect(m_ui.ok, &QPushButton::clicked, this, &QDialog::accept);

  const int dialog_width = std::max(width(), minimumSizeHint().width());
  setFixedSize(dialog_width, std::max(height(), layout()->totalHeightForWidth(dialog_width)));
}

AboutDialog::~AboutDialog() = default;

void AboutDialog::openThirdPartyNotices(QWidget* parent)
{
  QDialog* const dialog = new QDialog(parent);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setMinimumSize(700, 400);
  dialog->setWindowTitle(tr("DuckStation Third-Party Notices"));

  QVBoxLayout* const layout = new QVBoxLayout(dialog);
  QTextBrowser* const tb = new QTextBrowser(dialog);
  tb->setAcceptRichText(true);
  tb->setReadOnly(true);
  tb->setOpenExternalLinks(true);
  if (std::optional<std::string> notice =
        FileSystem::ReadFileToString(Path::Combine(EmuFolders::Resources, "thirdparty.html").c_str());
      notice.has_value())
  {
    tb->setText(QString::fromStdString(notice.value()));
  }
  else
  {
    tb->setText(tr("Missing thirdparty.html file. You should request it from where-ever you obtained DuckStation."));
  }
  layout->addWidget(tb, 1);

  QDialogButtonBox* const bb = new QDialogButtonBox(QDialogButtonBox::Ok, dialog);
  connect(bb, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
  layout->addWidget(bb, 0);

  dialog->open();
}
