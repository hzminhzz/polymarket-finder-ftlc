#include <shadcn/widgets.hpp>
#include <shadcn/controls.hpp>
#include <shadcn/data.hpp>
#include <shadcn/navigation.hpp>
#include <shadcn/canvas.hpp>

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QProcess>
#include <QScrollArea>
#include <QSpinBox>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimeZone>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <map>
#include <set>
#include <vector>

using namespace shadcn;

namespace {

QFont g_uiFont;
QFont g_uiHeaderFont;
QFont g_monoFont;

void installAppFonts(QApplication& app) {
    const char* uiPaths[] = {
        ":/fonts/BeVietnamPro-Regular.ttf",
        ":/fonts/BeVietnamPro-Medium.ttf",
        ":/fonts/BeVietnamPro-SemiBold.ttf",
        ":/fonts/BeVietnamPro-Bold.ttf"
    };
    const char* monoPaths[] = {
        ":/fonts/OpenMono-SemiCondensed.ttf",
        ":/fonts/OpenMono-SemiCondensedSemiBold.ttf"
    };
    QString uiFamily = QStringLiteral("Segoe UI");
    for (const char* p : uiPaths) {
        int id = QFontDatabase::addApplicationFont(QString::fromLatin1(p));
        if (id >= 0) {
            auto fams = QFontDatabase::applicationFontFamilies(id);
            if (!fams.isEmpty()) uiFamily = fams.first();
        }
    }
    QString monoFamily = QStringLiteral("Consolas");
    for (const char* p : monoPaths) {
        int id = QFontDatabase::addApplicationFont(QString::fromLatin1(p));
        if (id >= 0) {
            auto fams = QFontDatabase::applicationFontFamilies(id);
            if (!fams.isEmpty()) monoFamily = fams.first();
        }
    }
    g_uiFont = QFont(uiFamily, 10);
    g_uiFont.setStyleStrategy(QFont::PreferAntialias);
    g_uiFont.setHintingPreference(QFont::PreferDefaultHinting);
    app.setFont(g_uiFont);

    g_uiHeaderFont = QFont(uiFamily, 9);
    g_uiHeaderFont.setWeight(QFont::DemiBold);
    g_uiHeaderFont.setStyleStrategy(QFont::PreferAntialias);

    g_monoFont = QFont(monoFamily, 9);
    g_monoFont.setStyleStrategy(QFont::PreferAntialias);
    g_monoFont.setHintingPreference(QFont::PreferDefaultHinting);
}

struct MarketMeta {
    const char* id;
    const char* label;
};

constexpr MarketMeta kMarkets[] = {
    {"ALL", "🔥 ALL 9"},
    {"WEATHER", "🌦️ Weather"},
    {"POLITICS", "🏛️ Politics"},
    {"SPORTS", "⚽ Sports"},
    {"CRYPTO", "₿ Crypto"},
    {"ECONOMICS", "📊 Economics"},
    {"FINANCE", "💹 Finance"},
    {"TECH", "🤖 Tech"},
    {"CULTURE", "🎬 Culture"},
    {"MENTIONS", "🗣️ Mentions"},
    {"OVERALL", "🌐 Overall"},
};

QString fmtUsd(double v) {
    QString sign = v < 0 ? "-" : "+";
    double a = std::abs(v);
    if (a >= 1e6) return sign + "$" + QString::number(a / 1e6, 'f', 2) + "M";
    if (a >= 1e3) return sign + "$" + QString::number(a / 1e3, 'f', 1) + "k";
    return sign + "$" + QString::number(a, 'f', 0);
}

QString findDaemonBinary() {
    const QString appDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_WIN
    const QString exeName = "pm_wallet_ftlc.exe";
#else
    const QString exeName = "pm_wallet_ftlc";
#endif
    const QStringList candidates = {
        appDir + "/" + exeName,
        appDir + "/../" + exeName,
        appDir + "/../../build/" + exeName,
        QDir::currentPath() + "/build/" + exeName,
        QDir::currentPath() + "/" + exeName,
    };
    for (const auto& p : candidates) {
        if (QFileInfo::exists(p) && QFileInfo(p).isExecutable()) return QFileInfo(p).canonicalFilePath();
    }
    return exeName;
}

class PolymarketWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit PolymarketWindow(QWidget* parent = nullptr) : QMainWindow(parent) {
        setWindowTitle("Polymarket Pro Wallet Finder v11 — FTLC Turbo + chadcn Native");
        resize(1480, 900);

        auto* root = new QWidget(this);
        auto* rootLay = new QHBoxLayout(root);
        rootLay->setContentsMargins(0, 0, 0, 0);
        rootLay->setSpacing(0);
        setCentralWidget(root);


        // ==================== LEFT SIDEBAR ====================
        auto* sidebar = new QFrame(root);
        sidebar->setFixedWidth(275);
        auto* sbLay = new QVBoxLayout(sidebar);
        sbLay->setContentsMargins(14, 16, 14, 16);
        sbLay->setSpacing(12);

        auto* sbTitle = new QLabel("⚡ Finder v11 FTLC", sidebar);
        QFont tf = sbTitle->font(); tf.setPointSize(14); tf.setBold(true);
        sbTitle->setFont(tf);
        sbLay->addWidget(sbTitle);

        auto* sbPill = new Badge("FTLC 0.6.1 • 8 Plugins", sidebar);
        sbPill->setVariant(Variant::Secondary);
        sbLay->addWidget(sbPill);

        sbLay->addWidget(new Separator(Qt::Horizontal, sidebar));

        auto* winLbl = new QLabel("Cửa sổ dữ liệu (ngày)", sidebar);
        sbLay->addWidget(winLbl);
        windowSel_ = new Select(sidebar);
        windowSel_->addItem("90 ngày gần nhất", 90);
        windowSel_->addItem("180 ngày gần nhất", 180);
        windowSel_->addItem("365 ngày gần nhất", 365);
        windowSel_->addItem("Toàn thời gian (All-Time)", 0);
        windowSel_->setCurrentIndex(1);
        sbLay->addWidget(windowSel_);

        streamsLbl_ = new QLabel("Luồng HTTP/2 Multiplex: 64", sidebar);
        sbLay->addWidget(streamsLbl_);
        streamsSlider_ = new Slider(16.0, 128.0, sidebar);
        streamsSlider_->setValues({64.0});
        connect(streamsSlider_, &Slider::valuesChanged, this, [this](const QVector<double>& vals) {
            if (!vals.isEmpty()) {
                int v = static_cast<int>(vals[0]);
                streamsLbl_->setText(QString("Luồng HTTP/2 Multiplex: %1").arg(v));
            }
        });
        sbLay->addWidget(streamsSlider_);

        auto* ftlcCard = new Card(sidebar);
        ftlcCard->setTitle("FTLC 0.6.1 Plugin Core");
        ftlcCard->setDescription("soa · re · pmgate · sql · toml · layout");
        auto* ftlcInfo = new QLabel(
            "• SoA SIMD hot kernel (313B, 0 alloc)\n"
            "• pmgate: 10 thị trường + Alpha 0–100\n"
            "• re: DFA Regex gom kèo & tag\n"
            "• HTTP/2 Multiplex + AIMD 0×429", ftlcCard);
        ftlcInfo->setWordWrap(true);
        ftlcCard->content().addWidget(ftlcInfo);
        sbLay->addWidget(ftlcCard);

        auto* cacheCard = new Card(sidebar);
        cacheCard->setTitle("RAM + SQLite3 WAL Cache");
        cacheLbl_ = new QLabel("Đang kiểm tra cache...", cacheCard);
        cacheCard->content().addWidget(cacheLbl_);
        auto* clearBtn = new Button("🗑️ Xóa Cache", cacheCard);
        clearBtn->setVariant(Variant::Outline);
        clearBtn->setButtonSize(ButtonSize::Sm);
        connect(clearBtn, &QPushButton::clicked, this, &PolymarketWindow::clearCache);
        cacheCard->content().addWidget(clearBtn);
        sbLay->addWidget(cacheCard);

        sbLay->addStretch();
        rootLay->addWidget(sidebar);
        rootLay->addWidget(new Separator(Qt::Vertical, root));

        // ==================== MAIN CONTENT ====================
        auto* mainW = new QWidget(root);
        auto* mainLay = new QVBoxLayout(mainW);
        mainLay->setContentsMargins(18, 14, 18, 14);
        mainLay->setSpacing(10);

        // Header Row
        auto* hdrRow = new QHBoxLayout();
        auto* titleLbl = new QLabel("⚡ Polymarket Pro Wallet Finder v11", mainW);
        QFont hf = titleLbl->font(); hf.setPointSize(18); hf.setBold(true);
        titleLbl->setFont(hf);
        hdrRow->addWidget(titleLbl);
        daemonBadge_ = new Badge("HTTP/2 Daemon: Starting...", mainW);
        daemonBadge_->setVariant(Variant::Outline);
        hdrRow->addWidget(daemonBadge_);
        netBadge_ = new Badge("🌐 Local IP: Checking...", mainW);
        netBadge_->setVariant(Variant::Outline);
        hdrRow->addWidget(netBadge_);
        hdrRow->addStretch();
        mainLay->addLayout(hdrRow);
        toastAlert_ = new Alert(mainW);
        toastAlert_->setVisible(false);
        mainLay->addWidget(toastAlert_);

        // Tabs
        tabs_ = new Tabs(Qt::Horizontal, mainW);
        (void)tabs_->addTab("wf", "🏆 Quét Ví Đa Thị Trường");
        (void)tabs_->addTab("deep", "🔬 Deep Backtest & Entry DNA");
        (void)tabs_->addTab("viz", "📊 Phễu FTLC & Biểu Đồ");
        (void)tabs_->addTab("clob", "📡 Live CLOB Scanner");

        // -------- TAB 1: WALLET FINDER --------
        auto& wfPage = tabs_->addContent("wf");
        auto* wfLay = new QVBoxLayout(&wfPage);
        wfLay->setContentsMargins(0, 10, 0, 0);
        wfLay->setSpacing(10);

        // Multi-Market Toggle Chips in 2-row QGridLayout (fits cleanly on 1366x768 Windows laptops!)
        auto* chipGrid = new QGridLayout();
        chipGrid->setSpacing(6);
        selectedMkts_.insert("ALL");
        int idx = 0;
        for (const auto& m : kMarkets) {
            auto* tg = new Toggle(QString::fromUtf8(m.label), &wfPage);
            tg->setVariant(ToggleVariant::Outline);
            tg->setToggleSize(ToggleSize::Sm);
            tg->setChecked(QString::fromLatin1(m.id) == "ALL");
            QString mid = QString::fromLatin1(m.id);
            mktToggles_[mid] = tg;
            connect(tg, &QPushButton::clicked, this, [this, mid]() { onToggleMarket(mid); });
            chipGrid->addWidget(tg, idx / 6, idx % 6);
            ++idx;
        }
        wfLay->addLayout(chipGrid);

        // Controls Bar
        auto* ctrlRow = new QHBoxLayout();
        ctrlRow->setSpacing(8);

        rangeSel_ = new Select(&wfPage);
        rangeSel_->addItem("Gộp chéo (Month + All)", "CROSS_MA");
        rangeSel_->addItem("30 ngày (MONTH)", "MONTH");
        rangeSel_->addItem("Toàn thời gian (ALL)", "ALL");
        rangeSel_->addItem("7 ngày (WEEK)", "WEEK");
        ctrlRow->addWidget(new QLabel("Range:", &wfPage));
        ctrlRow->addWidget(rangeSel_);

        orderSel_ = new Select(&wfPage);
        orderSel_->addItem("PNL (Lợi nhuận)", "PNL");
        orderSel_->addItem("VOL (Khối lượng)", "VOL");
        ctrlRow->addWidget(new QLabel("Xếp hạng:", &wfPage));
        ctrlRow->addWidget(orderSel_);

        topSpin_ = new QSpinBox(&wfPage);
        topSpin_->setRange(20, 1000);
        topSpin_->setSingleStep(20);
        topSpin_->setValue(100);
        ctrlRow->addWidget(new QLabel("Top N:", &wfPage));
        ctrlRow->addWidget(topSpin_);

        mergeVolChk_ = new Checkbox("Gộp PNL+VOL", &wfPage);
        mergeVolChk_->setChecked(true);
        ctrlRow->addWidget(mergeVolChk_);

        ctrlRow->addStretch();
        scanBtn_ = new Button("⚡ QUÉT NHANH", &wfPage);
        scanBtn_->setVariant(Variant::Destructive);
        scanBtn_->setMinimumWidth(145);
        connect(scanBtn_, &QPushButton::clicked, this, &PolymarketWindow::startScan);
        ctrlRow->addWidget(scanBtn_);

        cancelBtn_ = new Button("⏹ Dừng", &wfPage);
        cancelBtn_->setVariant(Variant::Outline);
        cancelBtn_->setEnabled(false);
        connect(cancelBtn_, &QPushButton::clicked, this, &PolymarketWindow::cancelScan);
        ctrlRow->addWidget(cancelBtn_);
        wfLay->addLayout(ctrlRow);

        scanWatchdog_ = new QTimer(this);
        scanWatchdog_->setSingleShot(true);
        connect(scanWatchdog_, &QTimer::timeout, this, [this]() {
            if (scanning_) {
                cancelScan(true);
                progLbl_->setText("⚠️ Quá thời gian chờ (180s) — đã tự dừng & khởi động lại Daemon.");
            }
        });

        // Progress Bar + Status
        progLbl_ = new QLabel("Sẵn sàng — bấm ⚡ QUÉT NHANH để quét đa thị trường bằng FTLC 0.6.1", &wfPage);
        wfLay->addWidget(progLbl_);
        progBar_ = new Progress(&wfPage);
        progBar_->setRange(0, 100);
        progBar_->setValue(0);
        wfLay->addWidget(progBar_);

        // 4 KPI Cards (shadcn::Card)
        auto* kpiRow = new QHBoxLayout();
        kpiRow->setSpacing(10);
        auto makeKpi = [&](const QString& title, QLabel*& valOut, QLabel*& subOut) {
            auto* c = new Card(&wfPage);
            c->setTitle(title);
            valOut = new QLabel("—", c);
            QFont vf = valOut->font(); vf.setPointSize(20); vf.setBold(true);
            valOut->setFont(vf);
            subOut = new QLabel("Chưa quét", c);
            c->content().addWidget(valOut);
            c->content().addWidget(subOut);
            kpiRow->addWidget(c);
        };
        makeKpi("🟢 Đạt Chuẩn 4/4", kPass4_, kLbSub_);
        makeKpi("🟡 Sát Chuẩn 3/4", kPass3_, kT3Sub_);
        makeKpi("📐 E[max Z] (Bailey–LdP)", kEmax_, kFwerSub_);
        makeKpi("⚡ Thời gian & HTTP/2", kTime_, kNetSub_);
        wfLay->addLayout(kpiRow);

        // Filter & Action Toolbar
        auto* barRow = new QHBoxLayout();
        barRow->setSpacing(8);
        searchInput_ = new Input(&wfPage);
        searchInput_->setPlaceholderText("🔍 Tìm tên ví, 0x, hoặc thị trường...");
        searchInput_->setMaximumWidth(280);
        connect(searchInput_, &QLineEdit::textChanged, this, &PolymarketWindow::applyFilter);
        barRow->addWidget(searchInput_);

        gateFilter_ = new Select(&wfPage);
        gateFilter_->addItem("Tất cả (3/4 & 4/4)", 0);
        gateFilter_->addItem("Chỉ 4/4", 4);
        connect(gateFilter_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &PolymarketWindow::applyFilter);
        barRow->addWidget(gateFilter_);

        barRow->addStretch();
        auto* deepBtn = new Button("🔬 Soi Sâu & Backtest", &wfPage);
        deepBtn->setVariant(Variant::Default);
        deepBtn->setButtonSize(ButtonSize::Sm);
        connect(deepBtn, &QPushButton::clicked, this, &PolymarketWindow::openSelectedDeepBacktest);
        barRow->addWidget(deepBtn);

        auto* openBtn = new Button("🌐 Mở Polymarket ↗", &wfPage);
        openBtn->setVariant(Variant::Outline);
        openBtn->setButtonSize(ButtonSize::Sm);
        connect(openBtn, &QPushButton::clicked, this, &PolymarketWindow::openSelectedProfile);
        barRow->addWidget(openBtn);

        auto* copyBtn = new Button("📋 Copy 0x", &wfPage);
        copyBtn->setVariant(Variant::Outline);
        copyBtn->setButtonSize(ButtonSize::Sm);
        connect(copyBtn, &QPushButton::clicked, this, &PolymarketWindow::copySelectedAddress);
        barRow->addWidget(copyBtn);

        auto* csvBtn = new Button("📥 Tải CSV", &wfPage);
        csvBtn->setVariant(Variant::Secondary);
        csvBtn->setButtonSize(ButtonSize::Sm);
        connect(csvBtn, &QPushButton::clicked, this, &PolymarketWindow::exportCsv);
        barRow->addWidget(csvBtn);
        wfLay->addLayout(barRow);

        // Real shadcn::DataTable (v9.3.2 Exact Compact 10-Column UI)
        model_ = new QStandardItemModel(0, 10, this);
        model_->setHorizontalHeaderLabels({
            "Kết luận", "Tên ví", "Net PnL (ROI)", "Edge | Z (Δ)",
            "exTop5 (% lãi)", "30d gần nhất", "Độ đều (Kỳ 30d)",
            "Sự kiện (Kèo 30d)", "Giữ lệnh (K.bán / Đáo hạn)", "Địa chỉ 0x"
        });
        table_ = new DataTable(&wfPage);
        table_->setSourceModel(model_);
        table_->proxy().setSortRole(Qt::UserRole);
        table_->setSortingEnabled(true);
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setSelectionMode(QAbstractItemView::SingleSelection);
        table_->setFont(g_monoFont);
        table_->horizontalHeader()->setFont(g_uiHeaderFont);
        table_->horizontalHeader()->setStretchLastSection(true);
        table_->verticalHeader()->setDefaultSectionSize(32);
        connect(table_, &QTableView::doubleClicked, this, [this](const QModelIndex&) { openSelectedDeepBacktest(); });
        wfLay->addWidget(table_, 1);

        // Collapsible Warnings Drawer
        warnCollapsible_ = new Collapsible("⚠️ Chi tiết lưới thiếu & cảnh báo", &wfPage);
        warnText_ = new QPlainTextEdit(&wfPage);
        warnText_->setReadOnly(true);
        warnText_->setFont(g_monoFont);
        warnText_->setMaximumHeight(120);
        warnCollapsible_->setContentWidget(*warnText_);
        wfLay->addWidget(warnCollapsible_);

        // -------- TAB 2: DEEP BACKTEST & ENTRY DNA (100% LOCAL EVENT-DRIVEN) --------
        auto& deepPage = tabs_->addContent("deep");
        auto* deepOuterLay = new QVBoxLayout(&deepPage);
        deepOuterLay->setContentsMargins(0, 8, 0, 0);
        auto* deepScroll = new QScrollArea(&deepPage);
        deepScroll->setWidgetResizable(true);
        deepScroll->setFrameShape(QFrame::NoFrame);
        auto* deepInner = new QWidget(deepScroll);
        auto* deepLay = new QVBoxLayout(deepInner);
        deepLay->setContentsMargins(2, 2, 8, 8);
        deepLay->setSpacing(10);

        auto* dCtrlRow = new QHBoxLayout();
        dCtrlRow->setSpacing(8);
        deepAddrInput_ = new Input(deepInner);
        deepAddrInput_->setFont(g_monoFont);
        deepAddrInput_->setPlaceholderText("0x... dán địa chỉ ví hoặc double-click từ Tab 1");
        deepAddrInput_->setMinimumWidth(310);
        dCtrlRow->addWidget(deepAddrInput_, 1);

        deepLagSel_ = new Select(deepInner);
        deepLagSel_->addItem("Lag: 0s (Tức thì)", 0);
        deepLagSel_->addItem("Lag: 5m (300s)", 300);
        deepLagSel_->addItem("Lag: 1h (3600s)", 3600);
        deepLagSel_->setCurrentIndex(1);
        dCtrlRow->addWidget(deepLagSel_);

        deepSlipSpin_ = new QSpinBox(deepInner);
        deepSlipSpin_->setRange(0, 500);
        deepSlipSpin_->setValue(50);
        deepSlipSpin_->setSuffix(" bps");
        deepSlipSpin_->setToolTip("Trượt giá giả lập (basis points)");
        dCtrlRow->addWidget(deepSlipSpin_);

        deepStakeSpin_ = new QSpinBox(deepInner);
        deepStakeSpin_->setRange(10, 10000);
        deepStakeSpin_->setValue(100);
        deepStakeSpin_->setSingleStep(50);
        deepStakeSpin_->setPrefix("$");
        deepStakeSpin_->setToolTip("Vốn cố định mỗi lệnh copy");
        dCtrlRow->addWidget(deepStakeSpin_);

        deepRunBtn_ = new Button("⚡ Chạy Backtest", deepInner);
        deepRunBtn_->setVariant(Variant::Default);
        connect(deepRunBtn_, &QPushButton::clicked, this, [this]() {
            runDeepBacktest(deepAddrInput_->text().trimmed());
        });
        dCtrlRow->addWidget(deepRunBtn_);
        deepLay->addLayout(dCtrlRow);

        deepStatusLbl_ = new QLabel("Double-click bất kỳ ví nào ở Tab 1 hoặc dán địa chỉ 0x để chạy Event-Driven Copy-Lag Backtest + Entry DNA + Cluster ±15s.", deepInner);
        deepStatusLbl_->setStyleSheet("color:#94a3b8;font-size:12px;");
        deepLay->addWidget(deepStatusLbl_);

        // 4 Institutional KPI Cards
        auto* dKpiRow = new QHBoxLayout();
        dKpiRow->setSpacing(10);
        auto makeDeepKpi = [&](const QString& title, QLabel*& valLbl, QLabel*& subLbl) {
            auto* c = new Card(deepInner);
            c->setTitle(title);
            valLbl = new QLabel("—", c);
            valLbl->setStyleSheet("font-size:17px;font-weight:700;");
            valLbl->setWordWrap(true);
            subLbl = new QLabel("", c);
            subLbl->setStyleSheet("color:#94a3b8;font-size:11px;");
            subLbl->setWordWrap(true);
            c->content().addWidget(valLbl);
            c->content().addWidget(subLbl);
            dKpiRow->addWidget(c, 1);
        };
        makeDeepKpi("🏆 Crème Tier & Role", dKpiTier_, dKpiStyle_);
        makeDeepKpi("📈 Institutional Markout", dKpiMk_, dKpiPre_);
        makeDeepKpi("⚡ Copy-Lag Backtest", dKpiCopy_, dKpiDecay_);
        makeDeepKpi("🧬 Entry & Sizing DNA", dKpiSize_, dKpiTime_);
        deepLay->addLayout(dKpiRow);

        // Side-by-side Charts: Equity Curve + Entry Price Buckets
        auto* dChartsRow = new QHBoxLayout();
        dChartsRow->setSpacing(10);
        deepEqCard_ = new Card(deepInner);
        deepEqCard_->setTitle("📉 Đường cong Equity giả lập Copy-Trade ($)");
        deepEqCard_->setDescription("So sánh thực tế sau độ trễ copy + trượt giá");
        deepEqChart_ = new Chart(deepEqCard_);
        deepEqChart_->setChartType(ChartType::Line);
        deepEqChart_->setLegendVisible(true);
        deepEqChart_->setMinimumHeight(210);
        deepEqCard_->content().addWidget(deepEqChart_);
        dChartsRow->addWidget(deepEqCard_, 3);

        deepBktCard_ = new Card(deepInner);
        deepBktCard_->setTitle("🎯 Phân bổ vùng giá vào lệnh (Entry Buckets)");
        deepBktCard_->setDescription("<20¢ | 20–40¢ | 40–60¢ | 60–80¢ | >80¢");
        deepBktChart_ = new Chart(deepBktCard_);
        deepBktChart_->setChartType(ChartType::Bar);
        deepBktChart_->setLegendVisible(false);
        deepBktChart_->setMinimumHeight(210);
        deepBktCard_->content().addWidget(deepBktChart_);
        dChartsRow->addWidget(deepBktCard_, 2);
        deepLay->addLayout(dChartsRow);

        // Co-Timing Cluster Table (±15s)
        auto* clusCard = new Card(deepInner);
        clusCard->setTitle("🕸️ Cụm ví Co-Timing ±15s (Leader / Follower / Sybil Desk)");
        clusCard->setDescription("Double-click ví liên đới để soi sâu tiếp — Δt > 0 nghĩa là ví đó khớp SAU ví mục tiêu");
        deepClusModel_ = new QStandardItemModel(0, 6, this);
        deepClusModel_->setHorizontalHeaderLabels({
            "Vai trò", "Tên ví / Handle", "Co-Fills (±15s)", "Markets chung", "Độ trễ TB (Δt)", "Địa chỉ 0x"
        });
        deepClusTable_ = new DataTable(clusCard);
        deepClusTable_->setSourceModel(deepClusModel_);
        deepClusTable_->proxy().setSortRole(Qt::UserRole);
        deepClusTable_->setSortingEnabled(true);
        deepClusTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
        deepClusTable_->setSelectionMode(QAbstractItemView::SingleSelection);
        deepClusTable_->setFont(g_monoFont);
        deepClusTable_->horizontalHeader()->setFont(g_uiHeaderFont);
        deepClusTable_->horizontalHeader()->setStretchLastSection(true);
        deepClusTable_->verticalHeader()->setDefaultSectionSize(30);
        deepClusTable_->setMinimumHeight(140);
        deepClusTable_->setMaximumHeight(200);
        connect(deepClusTable_, &QTableView::doubleClicked, this, [this](const QModelIndex& idx) {
            if (!idx.isValid()) return;
            auto src = deepClusTable_->proxy().mapToSource(idx);
            QString peer = deepClusModel_->item(src.row(), 5)->text().trimmed();
            if (peer.startsWith("0x")) runDeepBacktest(peer);
        });
        clusCard->content().addWidget(deepClusTable_);
        deepLay->addWidget(clusCard);

        // Event-Driven Trade Log
        auto* logCard = new Card(deepInner);
        logCard->setTitle("🧾 Nhật ký Event-Driven Replay (40 sự kiện mới nhất)");
        deepLogOut_ = new QPlainTextEdit(logCard);
        deepLogOut_->setReadOnly(true);
        deepLogOut_->setFont(g_monoFont);
        deepLogOut_->setMinimumHeight(150);
        deepLogOut_->setMaximumHeight(220);
        deepLogOut_->setPlainText("Chưa có dữ liệu backtest.");
        logCard->content().addWidget(deepLogOut_);
        deepLay->addWidget(logCard);

        deepScroll->setWidget(deepInner);
        deepOuterLay->addWidget(deepScroll);

        // -------- TAB 3: FTLC PIPELINE CANVAS + MARKET CHART --------
        auto& vizPage = tabs_->addContent("viz");
        auto* vizLay = new QVBoxLayout(&vizPage);
        vizLay->setContentsMargins(0, 10, 0, 0);
        vizLay->setSpacing(10);

        auto* canvasCard = new Card(&vizPage);
        canvasCard->setTitle("FTLC 0.6.1 Multi-Market Pipeline (Interactive Circuit Canvas)");
        canvasCard->setDescription("Kéo / zoom để xem phễu lọc 4 chặng thời gian thực");
        funnelCanvas_ = new Canvas(canvasCard);
        funnelCanvas_->setPreset(CanvasPreset::Circuit);
        funnelCanvas_->setMinimumHeight(290);
        canvasCard->content().addWidget(funnelCanvas_);
        vizLay->addWidget(canvasCard, 1);

        auto* chartCard = new Card(&vizPage);
        chartCard->setTitle("Phân bổ ứng viên 4/4 & 3/4 theo thị trường");
        chartCard->setDescription("Cập nhật trực tiếp sau mỗi lần quét đa thị trường");
        mktChart_ = new Chart(chartCard);
        mktChart_->setChartType(ChartType::Bar);
        mktChart_->setLegendVisible(true);
        mktChart_->setMinimumHeight(240);
        chartCard->content().addWidget(mktChart_);
        vizLay->addWidget(chartCard, 1);

        updateFunnelCanvas(0, 0, 0, 0, 0, 0, 0);

        // -------- TAB 3: LIVE CLOB SCANNER --------
        auto& clobPage = tabs_->addContent("clob");
        auto* clobLay = new QVBoxLayout(&clobPage);
        clobLay->setContentsMargins(0, 10, 0, 0);
        auto* clobBtn = new Button("📡 Chạy pm_scanner + scanner_core_ftlc (8s)", &clobPage);
        clobBtn->setVariant(Variant::Default);
        clobOut_ = new QPlainTextEdit(&clobPage);
        clobOut_->setReadOnly(true);
        clobOut_->setFont(g_monoFont);
        clobOut_->setPlainText("Sẵn sàng thu thập sổ lệnh CLOB v2 bằng pm_scanner + scanner_core_ftlc.");
        connect(clobBtn, &QPushButton::clicked, this, &PolymarketWindow::runClobScanner);
        clobLay->addWidget(clobBtn, 0, Qt::AlignLeft);
        clobLay->addWidget(clobOut_, 1);

        mainLay->addWidget(tabs_, 1);
        rootLay->addWidget(mainW, 1);

        startDaemon();
    }

    ~PolymarketWindow() override {
        if (daemon_) {
            daemon_->disconnect(this);
            if (daemon_->state() != QProcess::NotRunning) {
                daemon_->closeWriteChannel();
                if (!daemon_->waitForFinished(500)) {
                    daemon_->kill();
                    daemon_->waitForFinished(500);
                }
            }
        }
    }

    void showNotice(const QString& title, const QString& desc) {
        if (!toastAlert_) return;
        toastAlert_->setTitle(title);
        toastAlert_->setDescription(desc);
        toastAlert_->setVisible(true);
        QTimer::singleShot(4500, toastAlert_, [this]() { if (toastAlert_) toastAlert_->setVisible(false); });
    }
    void triggerScanNow() { startScan(); }
    int runSelfTest() {
        // 1. Test 1366x768 laptop viewport fit
        resize(1366, 768);
        // 2. Test market toggle logic
        onToggleMarket("WEATHER");
        if (selectedMkts_.size() != 1 || !selectedMkts_.count("WEATHER")) return 10;
        onToggleMarket("CRYPTO");
        if (selectedMkts_.size() != 2 || !selectedMkts_.count("CRYPTO")) return 11;
        onToggleMarket("ALL");
        if (selectedMkts_.size() != 1 || !selectedMkts_.count("ALL")) return 12;
        // 3. Wait for scan result if triggered, then verify numeric sort + filter + tabs
        return 0;
    }
    int verifyPostScan() {
        if (model_->rowCount() < 1) return 20;
        // Sort by Net PnL (col 2) descending and verify strict numeric ordering!
        table_->sortByColumn(2, Qt::DescendingOrder);
        double prev = 1e18;
        for (int r = 0; r < std::min(15, table_->proxy().rowCount()); ++r) {
            double v = table_->proxy().data(table_->proxy().index(r, 2), Qt::UserRole).toDouble();
            if (v > prev + 1e-6) return 21;
            prev = v;
        }
        // Sort by Deflated Event-Z (col 3) descending and verify strict numeric ordering!
        table_->sortByColumn(3, Qt::DescendingOrder);
        prev = 1e18;
        for (int r = 0; r < std::min(15, table_->proxy().rowCount()); ++r) {
            double v = table_->proxy().data(table_->proxy().index(r, 3), Qt::UserRole).toDouble();
            if (v > prev + 1e-6) return 22;
            prev = v;
        }
        // Filter gate == 4/4
        gateFilter_->setCurrentIndex(1);
        for (int r = 0; r < model_->rowCount(); ++r) {
            if (model_->item(r, 0)->data(Qt::UserRole).toInt() != 4) return 23;
        }
        gateFilter_->setCurrentIndex(0);
        // Verify Copy 0x works
        table_->selectRow(0);
        copySelectedAddress();
        if (!QApplication::clipboard()->text().startsWith("0x")) return 24;
        // Switch through Tab 2 (Canvas + Chart) & Tab 3 (CLOB) to verify zero render crashes
        tabs_->setCurrentValue("viz");
        QCoreApplication::processEvents();
        grab().save("/tmp/chadcn_tab2_viz.png");
        tabs_->setCurrentValue("clob");
        QCoreApplication::processEvents();
        tabs_->setCurrentValue("wf");
        QCoreApplication::processEvents();
        grab().save("/tmp/chadcn_tab1_1366.png");
        return 0;
    }

private:
    void onToggleMarket(const QString& mid) {
        if (mid == "ALL") {
            selectedMkts_.clear();
            selectedMkts_.insert("ALL");
        } else {
            selectedMkts_.erase("ALL");
            if (selectedMkts_.count(mid)) {
                selectedMkts_.erase(mid);
                if (selectedMkts_.empty()) selectedMkts_.insert("ALL");
            } else {
                selectedMkts_.insert(mid);
            }
        }
        for (auto& [k, btn] : mktToggles_) {
            btn->setChecked(selectedMkts_.count(k) > 0);
        }
    }

    void startDaemon() {
        if (daemon_) {
            daemon_->disconnect(this);
            if (daemon_->state() != QProcess::NotRunning) {
                daemon_->kill();
                daemon_->waitForFinished(300);
            }
            daemon_->deleteLater();
            daemon_ = nullptr;
        }
        buf_.clear();
        daemon_ = new QProcess(this);
        const QString bin = findDaemonBinary();
        QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (dataDir.isEmpty()) dataDir = QCoreApplication::applicationDirPath() + "/data";
        QDir().mkpath(dataDir);
        const QString dbPath = dataDir + "/wallet_finder_v11.sqlite";
        connect(daemon_, &QProcess::readyReadStandardOutput, this, &PolymarketWindow::onDaemonOutput);
        connect(daemon_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [this](int, QProcess::ExitStatus) {
            if (scanWatchdog_) scanWatchdog_->stop();
            if (deepWatchdog_) deepWatchdog_->stop();
            if (deepRunBtn_) deepRunBtn_->setEnabled(true);
            if (scanning_) {
                scanning_ = false;
                scanBtn_->setEnabled(true);
                if (cancelBtn_) cancelBtn_->setEnabled(false);
                daemonBadge_->setText("Daemon: Restarting...");
                showNotice("FTLC Daemon khởi động lại", "Tự động khôi phục kết nối HTTP/2.");
                QTimer::singleShot(300, this, &PolymarketWindow::startDaemon);
            }
        });
        daemon_->start(bin, {"--daemon", "--db", dbPath});
        if (!daemon_->waitForStarted(2000)) {
            daemonBadge_->setText("Daemon: NOT FOUND");
            daemonBadge_->setVariant(Variant::Destructive);
            return;
        }
        daemonBadge_->setText("HTTP/2 Daemon: READY");
        daemonBadge_->setVariant(Variant::Secondary);
    }

    void sendDaemonLine(const QString& line) {
        if (!daemon_ || daemon_->state() != QProcess::Running) startDaemon();
        if (daemon_ && daemon_->state() == QProcess::Running) {
            daemon_->write((line + "\n").toUtf8());
        }
    }

    void clearCache() {
        if (scanning_) {
            showNotice("Đang quét", "Đợi quét xong rồi mới xóa cache.");
            return;
        }
        sendDaemonLine("{\"cmd\":\"cache_clear\"}");
    }

    void startScan() {
        if (scanning_) return;
        scanning_ = true;
        scanBtn_->setEnabled(false);
        if (cancelBtn_) cancelBtn_->setEnabled(true);
        if (scanWatchdog_) scanWatchdog_->start(180000);
        progBar_->setValue(5);
        progLbl_->setText("⚡ Đang gửi lệnh quét đa thị trường tới FTLC HTTP/2 Daemon...");

        QStringList mkts;
        for (const auto& m : selectedMkts_) mkts << m;
        const QString rng = rangeSel_->currentData().toString();
        const QString ord = orderSel_->currentData().toString();
        const int topN = topSpin_->value();
        const int winD = windowSel_->currentData().toInt();
        const int streams = streamsSlider_->values().isEmpty() ? 64 : static_cast<int>(streamsSlider_->values()[0]);
        const int mergeVol = mergeVolChk_->isChecked() ? 1 : 0;

        const QString cmd = QString("SCAN|%1|%2|%3|%4|%5|%6|%7")
            .arg(mkts.join(","), rng, ord)
            .arg(topN).arg(winD).arg(streams).arg(mergeVol);
        sendDaemonLine(cmd);
    }

    void onDaemonOutput() {
        buf_.append(daemon_->readAllStandardOutput());
        while (true) {
            int nl = buf_.indexOf('\n');
            if (nl < 0) break;
            QByteArray line = buf_.left(nl).trimmed();
            buf_.remove(0, nl + 1);
            if (line.isEmpty()) continue;

            QJsonParseError err{};
            QJsonDocument doc = QJsonDocument::fromJson(line, &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject()) continue;
            QJsonObject o = doc.object();
            const QString typ = o["type"].toString();
            if (typ == "ready" || typ == "cache_stats" || typ == "cache_clear" || typ == "geoblock") {
                if (o.contains("cached")) {
                    int cached = o["cached"].toInt();
                    int ram = o["ram"].toInt();
                    cacheLbl_->setText(QString("SQLite WAL: %1 bản ghi | RAM: %2").arg(cached).arg(ram));
                }
                if (o.contains("ip") && !o["ip"].toString().isEmpty()) {
                    const QString ip = o["ip"].toString();
                    const QString cc = o["country"].toString();
                    const QString px = o["proxy"].toString();
                    const bool blk = o["blocked"].toBool();
                    QString lbl = QString("🌐 %1 (%2)%3%4")
                        .arg(ip, cc.isEmpty() ? "??" : cc,
                             px.isEmpty() ? "" : " • Proxy",
                             blk ? " • Read-Only" : " • Local OK");
                    netBadge_->setText(lbl);
                    netBadge_->setVariant(blk ? Variant::Outline : Variant::Secondary);
                }
                if (typ == "cache_clear") showNotice("Đã xóa Cache", "SQLite WAL + RAM cache đã về 0.");
            } else if (typ == "clob_result") {
                handleClobResult(o);
            } else if (typ == "deep_result") {
                handleDeepResult(o);
            } else if (typ == "progress") {
                progBar_->setValue(static_cast<int>(o["pct"].toDouble() * 100.0));
                progLbl_->setText(o["msg"].toString());
            } else if (typ == "result") {
                handleScanResult(o);
            }
        }
    }

    void cancelScan(bool isTimeout = false) {
        if (!scanning_) return;
        if (scanWatchdog_) scanWatchdog_->stop();
        scanning_ = false;
        scanBtn_->setEnabled(true);
        if (cancelBtn_) cancelBtn_->setEnabled(false);
        if (!isTimeout) progLbl_->setText("⏹ Đã hủy quét — đang khôi phục Daemon...");
        if (daemon_ && daemon_->state() != QProcess::NotRunning) {
            daemon_->kill();
            daemon_->waitForFinished(500);
        }
        startDaemon();
    }

    void handleScanResult(const QJsonObject& d) {
        if (scanWatchdog_) scanWatchdog_->stop();
        scanning_ = false;
        scanBtn_->setEnabled(true);
        if (cancelBtn_) cancelBtn_->setEnabled(false);
        progBar_->setValue(100);
        const double elapsed = d["elapsed"].toDouble();
        const int totalLb = d["total_lb"].toInt();
        const int pass4 = d["pass4"].toInt();
        const int pass3 = d["pass3"].toInt();
        const int t3 = d["t3_audited"].toInt();
        const int dropS1 = d["drop_s1"].toInt();
        const int dropT1 = d["drop_t1"].toInt();
        const int dropT2 = d["drop_t2"].toInt();

        progLbl_->setText(QString("✅ Quét chuẩn v9.3.2 xong %1 ví (%2 thị trường) trong %3s — %4 ví 4/4, %5 ví 3/4")
            .arg(totalLb).arg(static_cast<int>(selectedMkts_.size()))
            .arg(QString::number(elapsed, 'f', 2)).arg(pass4).arg(pass3));

        kPass4_->setText(QString("%1 ví").arg(pass4));
        kLbSub_->setText(QString("LB thực quét: %1 ví").arg(totalLb));
        kPass3_->setText(QString("%1 ví").arg(pass3));
        kT3Sub_->setText(QString("Soi sâu Chặng 4: %1 ví").arg(t3));
        kEmax_->setText(QString("≈ %1").arg(QString::number(d["emax_z"].toDouble(), 'f', 2)));
        kFwerSub_->setText(QString("FWER 5%%: ≥ %1").arg(QString::number(d["fwer_z"].toDouble(), 'f', 2)));
        kTime_->setText(QString("%1s").arg(QString::number(elapsed, 'f', 2)));
        kNetSub_->setText(QString("HTTP: %1 | Cache: %2 | 429: %3")
            .arg(d["http_calls"].toInt()).arg(d["cache_hits"].toInt()).arg(d["rate_429"].toInt()));
        cacheLbl_->setText(QString("SQLite WAL: %1 bản ghi").arg(d["cached"].toInt()));

        lastCandidates_ = d["candidates"].toArray();
        populateTable();
        updateFunnelCanvas(totalLb, dropS1, dropT1, dropT2, t3, pass4, pass3);
        updateMarketChart();

        showNotice("Quét hoàn tất!",
            QString("%1 ví đạt 4/4 · %2 ví 3/4 trong %3s").arg(pass4).arg(pass3).arg(QString::number(elapsed, 'f', 2)));
    }

    void populateTable() {
        model_->removeRows(0, model_->rowCount());
        QStringList warnLines;
        const int minGate = gateFilter_->currentData().toInt();
        const QString q = searchInput_->text().trimmed().toLower();

        for (const auto& v : lastCandidates_) {
            QJsonObject c = v.toObject();
            int gates = c["gates"].toInt();
            if (minGate && gates < minGate) continue;
            QString name = c["name"].toString();
            QString addr = c["addr"].toString();
            QString pmkt = c["primary_market"].toString();
            if (!q.isEmpty() && !name.toLower().contains(q) && !addr.toLower().contains(q) && !pmkt.toLower().contains(q))
                continue;

            auto mkItem = [](const QString& txt, const QVariant& sortKey) {
                auto* it = new QStandardItem(txt);
                it->setData(sortKey, Qt::UserRole);
                it->setEditable(false);
                return it;
            };
            const double pnl = c["pnl"].toDouble();
            const double roi = c["roi"].toDouble();
            const double edge = c["edge"].toDouble();
            const double z = c["z"].toDouble();
            const double dz = c["deflated_z"].toDouble();
            const double ex5 = c["ex5"].toDouble();
            const double ex5Pct = c["ex5_pct"].toDouble();
            const double pnl30 = c["pnl30"].toDouble();
            const double roi30 = c["roi30"].toDouble();
            const int n30 = c["n30"].toInt();
            const int stPos = c["st_pos"].toInt();
            const int stTot = c["st_tot"].toInt();
            const int wfPos = c["wf_pos"].toInt();
            const int wfTot = c["wf_tot"].toInt();
            const int ev = c["events"].toInt();
            const int m30 = c["m30"].toInt();
            const double hold = c["med_hold"].toDouble();
            const double nosell = c["nosell"].toDouble();
            const double redeem = c["redeem"].toDouble();

            QString verdict = (gates == 4) ? "🟢 Đạt 4/4" : QString("🟡 Sát %1/4").arg(gates);
            QString holdStr = (hold >= 0.0) ? QString("%1h").arg(QString::number(hold, 'f', 1)) : "N/A";

            QList<QStandardItem*> row;
            row << mkItem(verdict, gates);
            row << mkItem(QString("%1 [%2]").arg(name.left(20), pmkt), name.toLower());
            row << mkItem(QString("%1 (%2%3%)").arg(fmtUsd(pnl)).arg(roi >= 0 ? "+" : "").arg(QString::number(roi, 'f', 1)), pnl);
            row << mkItem(QString("%1%2% | Z %3 (Δ %4%5)")
                .arg(edge >= 0 ? "+" : "").arg(QString::number(edge, 'f', 1))
                .arg(QString::number(z, 'f', 2))
                .arg(dz >= 0 ? "+" : "").arg(QString::number(dz, 'f', 2)), dz);
            row << mkItem(QString("%1 (%2%)").arg(fmtUsd(ex5)).arg(QString::number(ex5Pct, 'f', 0)), ex5);
            row << mkItem(QString("%1 (%2%3% | %4k)")
                .arg(fmtUsd(pnl30)).arg(roi30 >= 0 ? "+" : "").arg(QString::number(roi30, 'f', 0)).arg(n30), pnl30);
            row << mkItem(QString("%1/%2 kỳ | WF %3/%4").arg(stPos).arg(stTot).arg(wfPos).arg(wfTot), stPos * 100 + wfPos);
            row << mkItem(QString("%1 ev (%2/30d)").arg(ev).arg(m30), ev);
            row << mkItem(QString("%1 (%2% / %3%)").arg(holdStr).arg(QString::number(nosell, 'f', 0)).arg(QString::number(redeem, 'f', 0)), hold);
            row << mkItem(addr, addr);
            for (auto* it : row) it->setEditable(false);
            model_->appendRow(row);

            QString w = c["warnings"].toString().trimmed();
            if (!w.isEmpty()) {
                warnLines << QString("[%1/4] %2 (%3) [Core %4% | ≥85¢ %5% | Hedge %6%]: %7")
                    .arg(gates).arg(name, pmkt)
                    .arg(QString::number(c["core"].toDouble(), 'f', 0))
                    .arg(QString::number(c["high_fav"].toDouble(), 'f', 0))
                    .arg(QString::number(c["hedge"].toDouble(), 'f', 0))
                    .arg(w);
            }
        }
        table_->resizeColumnsToContents();
        warnText_->setPlainText(warnLines.isEmpty() ? "✅ Tất cả ứng viên hiển thị đều đạt chuẩn 4/4." : warnLines.join("\n"));
    }

    void applyFilter() { populateTable(); }

    QString currentSelectedAddr() const {
        auto idx = table_->currentIndex();
        if (!idx.isValid()) return {};
        auto src = table_->proxy().mapToSource(idx);
        return model_->item(src.row(), 9)->text();
    }

    void openSelectedProfile() {
        QString addr = currentSelectedAddr();
        if (addr.isEmpty()) return;
        QDesktopServices::openUrl(QUrl("https://polymarket.com/profile/" + addr));
    }

    void copySelectedAddress() {
        QString addr = currentSelectedAddr();
        if (addr.isEmpty()) return;
        QApplication::clipboard()->setText(addr);
        showNotice("Đã copy địa chỉ 0x", addr);
    }

    void exportCsv() {
        if (lastCandidates_.isEmpty()) return;
        QString path = QFileDialog::getSaveFileName(this, "Lưu CSV ứng viên v9.3.2 Parity", "polymarket_v12_parity.csv", "CSV (*.csv)");
        if (path.isEmpty()) return;
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) return;
        QTextStream ts(&f);
        ts << "gates,name,primary_market,pnl,roi,edge,z,deflated_z,ex5,ex5_pct,pnl30,roi30,n30,st_pos,st_tot,wf_pos,wf_tot,events,m30,med_hold,nosell,redeem,core,high_fav,hedge,warnings,addr\n";
        for (const auto& v : lastCandidates_) {
            QJsonObject c = v.toObject();
            ts << c["gates"].toInt() << ",\""
               << c["name"].toString().replace("\"", "\"\"") << "\"," << c["primary_market"].toString()
               << "," << c["pnl"].toDouble() << "," << c["roi"].toDouble()
               << "," << c["edge"].toDouble() << "," << c["z"].toDouble() << "," << c["deflated_z"].toDouble()
               << "," << c["ex5"].toDouble() << "," << c["ex5_pct"].toDouble()
               << "," << c["pnl30"].toDouble() << "," << c["roi30"].toDouble() << "," << c["n30"].toInt()
               << "," << c["st_pos"].toInt() << "," << c["st_tot"].toInt()
               << "," << c["wf_pos"].toInt() << "," << c["wf_tot"].toInt()
               << "," << c["events"].toInt() << "," << c["m30"].toInt()
               << "," << c["med_hold"].toDouble() << "," << c["nosell"].toDouble() << "," << c["redeem"].toDouble()
               << "," << c["core"].toDouble() << "," << c["high_fav"].toDouble() << "," << c["hedge"].toDouble()
               << ",\"" << c["warnings"].toString().replace("\"", "\"\"") << "\","
               << c["addr"].toString() << "\n";
        }
        showNotice("Đã xuất CSV", path);
    }

    void updateFunnelCanvas(int lb, int d1, int d2, int d3, int t3, int p4, int p3) {
        CanvasGraph g;
        auto mk = [](QString id, QString title, QString desc, QString badge, double x, double y, CanvasNodeStatus st) {
            CanvasNodeData n;
            n.id = id; n.title = title; n.description = desc; n.badge = badge;
            n.position = QPointF(x, y); n.size = QSizeF(195, 108); n.status = st;
            return n;
        };
        g.nodes.push_back(mk("lb", "Chặng 1: Leaderboard", QString("HTTP/2 Multiplex\n%1 ví unique").arg(lb), "9 Markets", 20, 70, CanvasNodeStatus::Succeeded));
        g.nodes.push_back(mk("t1", "Chặng 2: Fresh/NoSell", QString("Loại C1: %1\nLoại C2: %2").arg(d1).arg(d2), "Activity", 260, 70, CanvasNodeStatus::Succeeded));
        g.nodes.push_back(mk("t2", "Chặng 3: Bot Cap 30d", QString("500 kèo/req\nLoại C3: %1").arg(d3), "Timestamp", 500, 70, CanvasNodeStatus::Succeeded));
        g.nodes.push_back(mk("t3", "Chặng 4: FTLC SoA", QString("Soi sâu: %1 ví\npmgate + re DFA").arg(t3), "FTLC 0.6.1", 740, 70, CanvasNodeStatus::Running));
        g.nodes.push_back(mk("p4", "🟢 Đạt Chuẩn 4/4", QString("%1 ví Alpha").arg(p4), "Top Tier", 990, 15, CanvasNodeStatus::Succeeded));
        g.nodes.push_back(mk("p3", "🟡 Sát Chuẩn 3/4", QString("%1 ví Watchlist").arg(p3), "Audit", 990, 145, CanvasNodeStatus::Idle));

        g.edges.push_back({"e1", "lb", "t1", QString("%1 ví").arg(std::max(0, lb - d1))});
        g.edges.push_back({"e2", "t1", "t2", QString("%1 ví").arg(std::max(0, lb - d1 - d2))});
        g.edges.push_back({"e3", "t2", "t3", QString("%1 ví").arg(t3)});
        g.edges.push_back({"e4", "t3", "p4", QString("%1").arg(p4)});
        g.edges.push_back({"e5", "t3", "p3", QString("%1").arg(p3)});
        funnelCanvas_->setGraph(g);
    }

    void updateMarketChart() {
        QStringList labels = {"OVERALL", "WEATHER", "POLITICS", "SPORTS", "CRYPTO", "ECONOMICS", "FINANCE", "TECH", "CULTURE", "MENTIONS"};
        std::map<QString, double> c4, c3;
        for (const auto& v : lastCandidates_) {
            QJsonObject o = v.toObject();
            QString pm = o["primary_market"].toString();
            if (o["gates"].toInt() == 4) c4[pm] += 1.0;
            else c3[pm] += 1.0;
        }
        ChartSeries s4; s4.name = "Đạt 4/4"; s4.colour = Role::Chart1;
        ChartSeries s3; s3.name = "Sát 3/4"; s3.colour = Role::Chart2;
        for (const auto& l : labels) {
            s4.values.push_back(c4[l]);
            s3.values.push_back(c3[l]);
        }
        mktChart_->setLabels(labels);
        (void)mktChart_->setSeries({s4, s3});
    }

    void openSelectedDeepBacktest() {
        auto idx = table_->currentIndex();
        if (!idx.isValid()) {
            showNotice("Chưa chọn ví", "Hãy chọn một ví trong bảng trước khi bấm Soi Sâu.");
            return;
        }
        auto src = table_->proxy().mapToSource(idx);
        QString addr = model_->item(src.row(), 9)->text().trimmed();
        if (addr.isEmpty()) return;
        tabs_->setCurrentValue("deep");
        runDeepBacktest(addr);
    }

    void runDeepBacktest(const QString& addr) {
        if (scanning_) {
            showNotice("Đang quét Tab 1", "Vui lòng đợi Tab 1 quét xong hoặc bấm ⏹ Dừng trước khi chạy Deep Backtest.");
            return;
        }
        QString a = addr.trimmed();
        if (!a.startsWith("0x") || a.size() < 10) {
            showNotice("Địa chỉ không hợp lệ", "Vui lòng nhập địa chỉ ví 0x hợp lệ.");
            return;
        }
        deepAddrInput_->setText(a);
        const int lag = deepLagSel_->currentData().toInt();
        const int slip = deepSlipSpin_->value();
        const int stake = deepStakeSpin_->value();
        deepRunBtn_->setEnabled(false);
        if (!deepWatchdog_) {
            deepWatchdog_ = new QTimer(this);
            deepWatchdog_->setSingleShot(true);
            connect(deepWatchdog_, &QTimer::timeout, this, [this]() {
                if (deepRunBtn_ && !deepRunBtn_->isEnabled()) {
                    deepRunBtn_->setEnabled(true);
                    deepStatusLbl_->setText("⚠️ Quá thời gian chờ Deep Backtest (90s) — bấm Chạy Backtest để thử lại.");
                }
            });
        }
        deepWatchdog_->start(90000);
        deepStatusLbl_->setText(QString("⚡ Đang tải 1,500 sự kiện + price curves + REDEEMABLE_LOST + cụm ±15s cho %1...").arg(a));
        sendDaemonLine(QString("DEEP_ANALYZE|%1|%2|%3|%4").arg(a).arg(lag).arg(slip).arg(stake));
    }

    void handleDeepResult(const QJsonObject& d) {
        if (deepWatchdog_) deepWatchdog_->stop();
        deepRunBtn_->setEnabled(true);
        const QString addr = d["addr"].toString();
        const double elapsed = d["elapsed"].toDouble();
        const int evTotal = d["events_total"].toInt();
        const int buys = d["buys"].toInt();
        const int sells = d["sells"].toInt();
        const int redeems = d["redeems"].toInt();

        deepStatusLbl_->setText(
            QString("✅ Hoàn tất phân tích %1 trong %2s — %3 sự kiện (%4 Buy | %5 Sell | %6 Redeem)")
                .arg(addr).arg(QString::number(elapsed, 'f', 2))
                .arg(evTotal).arg(buys).arg(sells).arg(redeems));

        // Card 1: Tier, Role & Ghost Losses
        const QString tier = d["creme_tier"].toString();
        const QString role = d["role"].toString();
        const QString style = d["style"].toString();
        const int glCnt = d["ghost_loss_cnt"].toInt();
        const double glUsd = d["ghost_loss_usd"].toDouble();
        dKpiTier_->setText(QString("%1\n%2").arg(tier, role));
        dKpiStyle_->setText(QString("Style: %1 | Ghost Loss: %2 kèo (-%3)")
                                .arg(style).arg(glCnt).arg(fmtUsd(glUsd)));

        // Card 2: Markout & Pre-Entry Drift
        const double mk5 = d["mk5m_c"].toDouble();
        const double mk1h = d["mk1h_c"].toDouble();
        const double mk6h = d["mk6h_c"].toDouble();
        const double mk24 = d["mk24h_c"].toDouble();
        const double pre1h = d["pre1h_c"].toDouble();
        const double pre24 = d["pre24h_c"].toDouble();
        auto fmtC = [](double v) { return QString("%1%2¢").arg(v >= 0 ? "+" : "").arg(QString::number(v, 'f', 2)); };
        dKpiMk_->setText(QString("+1h: %1 | +24h: %2").arg(fmtC(mk1h), fmtC(mk24)));
        dKpiPre_->setText(QString("+5m: %1 | +6h: %2 | Drift -1h: %3 | -24h: %4")
                              .arg(fmtC(mk5), fmtC(mk6h), fmtC(pre1h), fmtC(pre24)));

        // Card 3: Copy-Lag Backtest
        const double cPnl = d["copy_pnl"].toDouble();
        const double cRoi = d["copy_roi"].toDouble();
        const double cSharpe = d["copy_sharpe"].toDouble();
        const double cWr = d["copy_winrate"].toDouble();
        const double cPf = d["copy_pf"].toDouble();
        const double cMdd = d["copy_mdd"].toDouble();
        const double c5m = d["copy_5m_pnl"].toDouble();
        const double c1h = d["copy_1h_pnl"].toDouble();
        dKpiCopy_->setText(QString("%1 (ROI %2%)").arg(fmtUsd(cPnl), QString::number(cRoi, 'f', 1)));
        dKpiDecay_->setText(QString("Sharpe %1 | WR %2% | PF %3 | MDD %4 | 5m:%5 vs 1h:%6")
                                .arg(QString::number(cSharpe, 'f', 2))
                                .arg(QString::number(cWr, 'f', 1))
                                .arg(QString::number(cPf, 'f', 2))
                                .arg(fmtUsd(cMdd), fmtUsd(c5m), fmtUsd(c1h)));

        // Card 4: Entry & Sizing DNA
        const double pyrPct = d["pyramid_pct"].toDouble();
        const int pyrUp = d["pyramid_up"].toInt();
        const int avgDn = d["avg_down"].toInt();
        const int peakUtc = d["peak_utc"].toInt();
        const double holdH = d["avg_hold_h"].toDouble();
        const double medStake = d["med_stake"].toDouble();
        dKpiSize_->setText(QString("Pyramid-Up: %1% (%2/%3)")
                               .arg(QString::number(pyrPct, 'f', 0)).arg(pyrUp).arg(pyrUp + avgDn));
        dKpiTime_->setText(QString("Peak UTC: %1:00 | Hold TB: %2h | Median Stake: %3")
                               .arg(peakUtc, 2, 10, QChar('0'))
                               .arg(QString::number(holdH, 'f', 1))
                               .arg(fmtUsd(medStake)));

        // Chart 1: Copy Equity Curve
        const double wPnl = d["wallet_pnl"].toDouble();
        const double wMdd = d["wallet_mdd"].toDouble();
        deepEqCard_->setDescription(QString("Ví gốc Net PnL: %1 (MDD %2) | Copy Lag %3s, Slip %4 bps, Stake $%5")
                                        .arg(fmtUsd(wPnl), fmtUsd(wMdd))
                                        .arg(d["lag_sec"].toInt())
                                        .arg(QString::number(d["slip_bps"].toDouble(), 'f', 0))
                                        .arg(QString::number(d["copy_stake"].toDouble(), 'f', 0)));
        const auto eqArr = d["eq_curve"].toArray();
        QStringList eqLabels;
        ChartSeries cSer;
        cSer.name = "Copy-Sim Equity ($)";
        cSer.colour = Role::Chart1;
        for (int i = 0; i < eqArr.size(); ++i) {
            QJsonObject pt = eqArr[i].toObject();
            eqLabels << QString::number(i + 1);
            cSer.values.push_back(pt["c"].toDouble());
        }
        deepEqChart_->setLabels(eqLabels);
        (void)deepEqChart_->setSeries({cSer});

        // Chart 2: Entry Price Buckets
        const auto bArr = d["buckets"].toArray();
        QStringList bLabels = {"<20¢", "20-40¢", "40-60¢", "60-80¢", ">80¢"};
        ChartSeries bSer;
        bSer.name = "Số lệnh BUY";
        bSer.colour = Role::Chart2;
        QStringList mkParts;
        for (int i = 0; i < 5; ++i) {
            QJsonObject bo = (i < bArr.size()) ? bArr[i].toObject() : QJsonObject{};
            bSer.values.push_back(bo["cnt"].toDouble());
            if (bo["cnt"].toInt() > 0) {
                mkParts << QString("%1:%2").arg(bLabels[i], fmtC(bo["mk1h_c"].toDouble()));
            }
        }
        deepBktCard_->setDescription(mkParts.isEmpty() ? "Chưa có lệnh BUY" : ("Markout +1h: " + mkParts.join(" | ")));
        deepBktChart_->setLabels(bLabels);
        (void)deepBktChart_->setSeries({bSer});

        // Co-Timing Cluster Table
        deepClusModel_->removeRows(0, deepClusModel_->rowCount());
        const auto clArr = d["clusters"].toArray();
        for (const auto& v : clArr) {
            QJsonObject c = v.toObject();
            QList<QStandardItem*> row;
            auto mkStr = [](const QString& s) {
                auto* it = new QStandardItem(s);
                it->setEditable(false);
                it->setData(s, Qt::UserRole);
                return it;
            };
            auto mkNum = [](const QString& disp, double val) {
                auto* it = new QStandardItem(disp);
                it->setEditable(false);
                it->setData(val, Qt::UserRole);
                return it;
            };
            const double dt = c["avg_dt"].toDouble();
            row << mkStr(c["role"].toString())
                << mkStr(c["name"].toString())
                << mkNum(QString::number(c["co_fills"].toInt()), c["co_fills"].toDouble())
                << mkNum(QString::number(c["mkts"].toInt()), c["mkts"].toDouble())
                << mkNum(QString("%1%2s").arg(dt >= 0 ? "+" : "").arg(QString::number(dt, 'f', 1)), dt)
                << mkStr(c["addr"].toString());
            deepClusModel_->appendRow(row);
        }
        deepClusTable_->resizeColumnsToContents();

        // Event-Driven Log
        const auto lgArr = d["logs"].toArray();
        QStringList logLines;
        for (const auto& v : lgArr) {
            QJsonObject l = v.toObject();
            const qint64 ts = static_cast<qint64>(l["ts"].toDouble());
            QString tStr = QDateTime::fromSecsSinceEpoch(ts, QTimeZone::utc()).toString("MM-dd HH:mm");
            logLines << QString("[%1 UTC] %2 @ %3¢ | Size %4 | Mk+1h %5 | CopyPnL %6 | %7")
                            .arg(tStr, l["act"].toString().leftJustified(6))
                            .arg(QString::number(l["px"].toDouble() * 100.0, 'f', 1), 4)
                            .arg(fmtUsd(l["usdc"].toDouble()), 9)
                            .arg(fmtC(l["mk1h_c"].toDouble()), 7)
                            .arg(fmtUsd(l["cpnl"].toDouble()), 8)
                            .arg(l["title"].toString());
        }
        deepLogOut_->setPlainText(logLines.isEmpty() ? "Không có sự kiện." : logLines.join("\n"));
    }

    void runClobScanner() {
        clobOut_->setPlainText("⚡ Đang quét trực tiếp Gamma API + CLOB Orderbooks từ mạng máy bạn...");
        sendDaemonLine("CLOB_SCAN|20");
    }

    void handleClobResult(const QJsonObject& d) {
        const double elapsed = d["elapsed"].toDouble();
        const auto books = d["books"].toArray();
        QStringList lines;
        lines << QString("=== Live Polymarket CLOB Snapshot (%1 markets trong %2s — trực tiếp từ IP máy bạn) ===")
                     .arg(books.size()).arg(QString::number(elapsed, 'f', 2));
        lines << "";
        for (const auto& v : books) {
            QJsonObject b = v.toObject();
            lines << QString("• %1").arg(b["question"].toString());
            lines << QString("  Vol24h: %1 | Bid: %2 ($%3) | Ask: %4 ($%5) | Spread: %6 bps")
                         .arg(fmtUsd(b["vol24"].toDouble()))
                         .arg(QString::number(b["bid"].toDouble(), 'f', 3))
                         .arg(QString::number(b["bid_depth"].toDouble(), 'f', 0))
                         .arg(QString::number(b["ask"].toDouble(), 'f', 3))
                         .arg(QString::number(b["ask_depth"].toDouble(), 'f', 0))
                         .arg(QString::number(b["spread_bps"].toDouble(), 'f', 0));
        }
        clobOut_->setPlainText(lines.join("\n"));
    }

    Alert* toastAlert_ = nullptr;
    Tabs* tabs_ = nullptr;
    Badge* daemonBadge_ = nullptr;
    Badge* netBadge_ = nullptr;
    Select* windowSel_ = nullptr;
    Select* rangeSel_ = nullptr;
    Select* orderSel_ = nullptr;
    Select* gateFilter_ = nullptr;
    Slider* streamsSlider_ = nullptr;
    QLabel* streamsLbl_ = nullptr;
    QLabel* cacheLbl_ = nullptr;
    QSpinBox* topSpin_ = nullptr;
    Checkbox* mergeVolChk_ = nullptr;
    Button* scanBtn_ = nullptr;
    Button* cancelBtn_ = nullptr;
    QTimer* scanWatchdog_ = nullptr;
    QTimer* deepWatchdog_ = nullptr;
    Progress* progBar_ = nullptr;
    QLabel* progLbl_ = nullptr;
    QLabel *kPass4_ = nullptr, *kLbSub_ = nullptr, *kPass3_ = nullptr, *kT3Sub_ = nullptr;
    QLabel *kEmax_ = nullptr, *kFwerSub_ = nullptr, *kTime_ = nullptr, *kNetSub_ = nullptr;
    Input* searchInput_ = nullptr;
    QStandardItemModel* model_ = nullptr;
    DataTable* table_ = nullptr;
    Collapsible* warnCollapsible_ = nullptr;
    QPlainTextEdit* warnText_ = nullptr;
    Canvas* funnelCanvas_ = nullptr;
    Chart* mktChart_ = nullptr;
    QPlainTextEdit* clobOut_ = nullptr;
    // Tab 2: Deep Backtest & Entry DNA widgets
    Input* deepAddrInput_ = nullptr;
    Select* deepLagSel_ = nullptr;
    QSpinBox* deepSlipSpin_ = nullptr;
    QSpinBox* deepStakeSpin_ = nullptr;
    Button* deepRunBtn_ = nullptr;
    QLabel* deepStatusLbl_ = nullptr;
    QLabel *dKpiTier_ = nullptr, *dKpiStyle_ = nullptr;
    QLabel *dKpiMk_ = nullptr, *dKpiPre_ = nullptr;
    QLabel *dKpiCopy_ = nullptr, *dKpiDecay_ = nullptr;
    QLabel *dKpiSize_ = nullptr, *dKpiTime_ = nullptr;
    Card *deepEqCard_ = nullptr, *deepBktCard_ = nullptr;
    Chart *deepEqChart_ = nullptr, *deepBktChart_ = nullptr;
    QStandardItemModel* deepClusModel_ = nullptr;
    DataTable* deepClusTable_ = nullptr;
    QPlainTextEdit* deepLogOut_ = nullptr;

    std::map<QString, Toggle*> mktToggles_;
    std::set<QString> selectedMkts_;
    QJsonArray lastCandidates_;
    bool scanning_ = false;
    QProcess* daemon_ = nullptr;
    QByteArray buf_;
};

} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    shadcn::install(app, shadcn::Theme::neutral(shadcn::ColorMode::Dark));
    installAppFonts(app);

    PolymarketWindow win;
    win.show();

    // Optional headless smoke-test & screenshot capture flag
    QString shotPath;
    bool autoScan = false;
    for (int i = 1; i < argc; ++i) {
        if (QString::fromLocal8Bit(argv[i]) == "--screenshot" && i + 1 < argc) {
            shotPath = QString::fromLocal8Bit(argv[++i]);
        } else if (QString::fromLocal8Bit(argv[i]) == "--autoscan") {
            autoScan = true;
        }
    }
    if (autoScan) {
        QTimer::singleShot(400, &win, [&win]() { win.triggerScanNow(); });
    }
    bool selfTest = false;
    for (int i = 1; i < argc; ++i) {
        if (QString::fromLocal8Bit(argv[i]) == "--selftest") selfTest = true;
    }
    int testRc = 0;
    if (selfTest) {
        testRc = win.runSelfTest();
        if (testRc != 0) return testRc;
        QTimer::singleShot(350, &win, [&win]() { win.triggerScanNow(); });
        QTimer::singleShot(8500, &win, [&win, &testRc]() {
            testRc = win.verifyPostScan();
            QApplication::quit();
        });
    } else if (!shotPath.isEmpty()) {
        QTimer::singleShot(autoScan ? 6500 : 800, &win, [&win, shotPath]() {
            win.grab().save(shotPath);
            QApplication::quit();
        });
    }
    int rc = app.exec();
    return selfTest ? testRc : rc;
}

#include "main.moc"
