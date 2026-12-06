#include "AskPdfSettingsDialog.h"

#include "AskPdfModelCombo.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QShowEvent>
#include <QSpinBox>
#include <QVBoxLayout>
#include <limits>

namespace Rag {
namespace {

void applyLabelStyle(QLabel* label, const QString& color) {
    label->setStyleSheet(
        color.isEmpty() ? QString() : QStringLiteral("color: %1;").arg(color));
}

}  // namespace

AskPdfSettingsDialog::AskPdfSettingsDialog(const RagSettings& settings,
                                           QWidget* parent)
    : QDialog(parent),
      m_initial(settings.normalized()),
      m_probe(new OllamaProbe(this)) {
    buildUi();

    connect(m_probe, &OllamaProbe::modelsFetched, this,
            &AskPdfSettingsDialog::onModelsFetched);
    connect(m_probe, &OllamaProbe::embeddingTested, this,
            &AskPdfSettingsDialog::onEmbeddingTested);
    connect(m_probe, &OllamaProbe::chatTested, this,
            &AskPdfSettingsDialog::onChatTested);
}

AskPdfSettingsDialog::~AskPdfSettingsDialog() { cancelProbes(); }

void AskPdfSettingsDialog::buildUi() {
    setWindowTitle(QStringLiteral("Ask PDF 本地 AI 设置"));
    setModal(true);

    auto* layout = new QVBoxLayout(this);

    m_serviceStatus = new QLabel(QStringLiteral("尚未检查连接"), this);
    m_serviceStatus->setWordWrap(true);
    layout->addWidget(m_serviceStatus);

    auto* form = new QFormLayout();
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    auto* endpointRow = new QHBoxLayout();
    m_endpointEdit = new QLineEdit(m_initial.endpoint, this);
    m_endpointEdit->setPlaceholderText(
        QStringLiteral("http://127.0.0.1:11434"));
    endpointRow->addWidget(m_endpointEdit, 1);
    m_refreshButton = new QPushButton(QStringLiteral("刷新模型"), this);
    endpointRow->addWidget(m_refreshButton);
    form->addRow(QStringLiteral("Ollama 地址"), endpointRow);

    m_embedCombo = new QComboBox(this);
    m_embedCombo->setEditable(true);
    m_embedCombo->setInsertPolicy(QComboBox::NoInsert);
    m_embedCombo->setEditText(m_initial.embedModel);
    form->addRow(QStringLiteral("Embedding 模型"), m_embedCombo);

    m_embeddingStatus = new QLabel(QStringLiteral("尚未检查"), this);
    m_embeddingStatus->setWordWrap(true);
    form->addRow(QString(), m_embeddingStatus);

    m_chatCombo = new QComboBox(this);
    m_chatCombo->setEditable(true);
    m_chatCombo->setInsertPolicy(QComboBox::NoInsert);
    m_chatCombo->setEditText(m_initial.chatModel);
    form->addRow(QStringLiteral("Chat 模型"), m_chatCombo);

    m_chatStatus = new QLabel(QStringLiteral("尚未检查"), this);
    m_chatStatus->setWordWrap(true);
    form->addRow(QString(), m_chatStatus);

    layout->addLayout(form);

    m_answerCheck = new QCheckBox(QStringLiteral("启用 AI 回答"), this);
    m_answerCheck->setChecked(m_initial.answerEnabled);
    layout->addWidget(m_answerCheck);

    auto* advanced = new QGroupBox(QStringLiteral("问答选项"), this);
    auto* options = new QFormLayout(advanced);
    auto addOption = [advanced, options](const QString& text, bool checked) {
        auto* check = new QCheckBox(text, advanced);
        check->setChecked(checked);
        options->addRow(check);
        return check;
    };
    m_fullDocumentCheck = addOption(QStringLiteral("预算允许时使用全文"),
                                    m_initial.fullDocumentModeEnabled);
    m_hardInterceptionCheck =
        addOption(QStringLiteral("拦截低置信度回答（需已校准规则）"),
                  m_initial.hardInterceptionEnabled);
    m_graphCheck = addOption(QStringLiteral("扩展章节及交叉引用证据"),
                             m_initial.graphExpansionEnabled);
    m_rewriteCheck = addOption(QStringLiteral("证据不足时重写一次问题"),
                               m_initial.queryRewriteEnabled);
    m_llmRewriteCheck = addOption(QStringLiteral("使用回答模型重写问题"),
                                  m_initial.llmQueryRewriteEnabled);
    m_llmRewriteCheck->setEnabled(m_rewriteCheck->isChecked());
    connect(m_rewriteCheck, &QCheckBox::toggled, m_llmRewriteCheck,
            &QWidget::setEnabled);
    m_visionCheck = addOption(QStringLiteral("附带最多两页图像（需视觉模型）"),
                              m_initial.visionAttachmentEnabled);
    m_visionStatus = new QLabel(QStringLiteral("视觉能力尚未检查"), advanced);
    m_visionStatus->setWordWrap(true);
    options->addRow(m_visionStatus);

    m_keepAliveCombo = new QComboBox(advanced);
    m_keepAliveCombo->addItem(
        QStringLiteral("遵循服务默认值"),
        static_cast<int>(KeepAlivePolicy::FollowServerDefault));
    m_keepAliveCombo->addItem(
        QStringLiteral("回答后立即释放"),
        static_cast<int>(KeepAlivePolicy::ReleaseAfterReply));
    m_keepAliveCombo->addItem(
        QStringLiteral("保留模型 10 分钟"),
        static_cast<int>(KeepAlivePolicy::ExtendRetention));
    m_keepAliveCombo->setCurrentIndex(m_keepAliveCombo->findData(
        static_cast<int>(m_initial.keepAlivePolicy)));
    options->addRow(QStringLiteral("模型保留"), m_keepAliveCombo);
    m_timeoutSpin = new QSpinBox(advanced);
    m_timeoutSpin->setRange(1, std::numeric_limits<int>::max());
    m_timeoutSpin->setSuffix(QStringLiteral(" ms"));
    m_timeoutSpin->setValue(m_initial.requestTimeoutMs);
    options->addRow(QStringLiteral("整轮超时"), m_timeoutSpin);

    auto* rulesRow = new QHBoxLayout();
    m_gatingRulesEdit = new QLineEdit(m_initial.gatingRulesPath, advanced);
    m_gatingRulesEdit->setPlaceholderText(
        QStringLiteral("未选择时仅提示，不硬拦截"));
    rulesRow->addWidget(m_gatingRulesEdit, 1);
    auto* browseRules = new QPushButton(QStringLiteral("选择…"), advanced);
    rulesRow->addWidget(browseRules);
    connect(browseRules, &QPushButton::clicked, this, [this]() {
        const QString path = QFileDialog::getOpenFileName(
            this, QStringLiteral("选择本地校准规则"), m_gatingRulesEdit->text(),
            QStringLiteral("JSON (*.json);;所有文件 (*)"));
        if (!path.isEmpty())
            m_gatingRulesEdit->setText(path);
    });
    options->addRow(QStringLiteral("校准规则"), rulesRow);
    layout->addWidget(advanced);

    m_hint = new QLabel(
        QStringLiteral("关闭回答生成后，仍可使用本地证据搜索；Embedding 模型"
                       "就绪时，语义检索也会继续工作。"),
        this);
    m_hint->setWordWrap(true);
    layout->addWidget(m_hint);

    auto* note = new QLabel(
        QStringLiteral("更换 Embedding 模型或地址后，已打开文档会按新配置补齐"
                       "向量，不会重新提取文本。测试连接成功只代表服务与模型"
                       "当前可用，不代表本文档的向量已经生成。"),
        this);
    note->setWordWrap(true);
    note->setEnabled(false);
    layout->addWidget(note);

    auto* buttons = new QHBoxLayout();
    m_testButton = new QPushButton(QStringLiteral("测试连接"), this);
    buttons->addWidget(m_testButton);
    m_cancelButton = new QPushButton(QStringLiteral("取消检查"), this);
    m_cancelButton->hide();
    buttons->addWidget(m_cancelButton);
    buttons->addStretch(1);

    auto* box = new QDialogButtonBox(
        QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
    box->button(QDialogButtonBox::Save)->setText(QStringLiteral("保存"));
    box->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    buttons->addWidget(box);
    layout->addLayout(buttons);

    connect(m_testButton, &QPushButton::clicked, this,
            &AskPdfSettingsDialog::testConnection);
    connect(m_refreshButton, &QPushButton::clicked, this,
            &AskPdfSettingsDialog::refreshModels);
    connect(m_cancelButton, &QPushButton::clicked, this, [this]() {
        cancelProbes();
        m_serviceStatus->setText(QStringLiteral("已取消检查"));
        m_embeddingStatus->setText(QStringLiteral("已取消检查"));
        m_chatStatus->setText(QStringLiteral("已取消检查"));
        applyLabelStyle(m_serviceStatus, QString());
        applyLabelStyle(m_embeddingStatus, QString());
        applyLabelStyle(m_chatStatus, QString());
    });
    connect(box, &QDialogButtonBox::accepted, this,
            &AskPdfSettingsDialog::saveSettings);
    connect(box, &QDialogButtonBox::rejected, this, [this]() {
        cancelProbes();
        reject();
    });
    connect(m_endpointEdit, &QLineEdit::textEdited, this,
            &AskPdfSettingsDialog::onEndpointEdited);
    connect(m_embedCombo, &QComboBox::editTextChanged, this, [this]() {
        if (!m_updatingModels) {
            m_embedModelTouched = true;
            cancelProbes();
            resetStatuses();
        }
    });
    connect(m_chatCombo, &QComboBox::editTextChanged, this, [this]() {
        if (!m_updatingModels) {
            cancelProbes();
            resetStatuses();
            m_visionModels.clear();
            updateVisionCapability();
        }
    });
}

void AskPdfSettingsDialog::showEvent(QShowEvent* event) {
    QDialog::showEvent(event);
    if (!m_started) {
        m_started = true;
        refreshModels();
    }
}

void AskPdfSettingsDialog::closeEvent(QCloseEvent* event) {
    cancelProbes();
    QDialog::closeEvent(event);
}

void AskPdfSettingsDialog::onEndpointEdited() {
    cancelProbes();
    resetStatuses();
    m_visionModels.clear();
    updateVisionCapability();
}

void AskPdfSettingsDialog::updateVisionCapability() {
    m_chatVisionCapable =
        m_visionModels.contains(ModelCombo::selectedTag(m_chatCombo));
    m_visionStatus->setText(
        m_chatVisionCapable
            ? QStringLiteral("已确认当前模型支持视觉输入")
            : QStringLiteral("当前模型未确认支持视觉输入，将使用文本证据"));
}

void AskPdfSettingsDialog::cancelProbes() {
    m_probe->cancelAll();
    m_probeQueue.clear();
    m_pendingProbes = 0;
    if (m_cancelButton) {
        m_cancelButton->hide();
    }
}

void AskPdfSettingsDialog::abortProbeQueue(const QString& reason) {
    const QStringList queued = m_probeQueue;
    for (const QString& kind : queued) {
        QLabel* label = kind == QStringLiteral("embedding") ? m_embeddingStatus
                                                            : m_chatStatus;
        label->setText(reason);
        applyLabelStyle(label, QStringLiteral("#8a6d3b"));
    }
    m_probeQueue.clear();
    m_pendingProbes = 0;
    if (m_cancelButton) {
        m_cancelButton->hide();
    }
}

void AskPdfSettingsDialog::startNextProbe() {
    if (m_probeQueue.isEmpty()) {
        return;
    }
    QString endpoint;
    if (!validEndpoint(&endpoint)) {
        abortProbeQueue(QStringLiteral("未检查：地址无效"));
        return;
    }
    const QString kind = m_probeQueue.takeFirst();
    if (kind == QStringLiteral("embedding")) {
        const QString model = ModelCombo::selectedTag(m_embedCombo);
        if (model.isEmpty()) {
            startNextProbe();
            return;
        }
        m_embeddingStatus->setText(QStringLiteral("正在检查..."));
        applyLabelStyle(m_embeddingStatus, QStringLiteral("#8a6d3b"));
        m_probe->testEmbedding(endpoint, model);
        return;
    }
    const QString model = ModelCombo::selectedTag(m_chatCombo);
    if (model.isEmpty()) {
        startNextProbe();
        return;
    }
    m_chatStatus->setText(QStringLiteral("正在检查..."));
    applyLabelStyle(m_chatStatus, QStringLiteral("#8a6d3b"));
    m_probe->testChat(endpoint, model);
}

void AskPdfSettingsDialog::beginProbes(int count) {
    m_pendingProbes = qMax(0, count);
    if (m_cancelButton) {
        m_cancelButton->setVisible(m_pendingProbes > 0);
    }
}

void AskPdfSettingsDialog::endProbe() {
    if (m_pendingProbes > 0) {
        --m_pendingProbes;
    }
    if (m_pendingProbes == 0 && m_cancelButton) {
        m_cancelButton->hide();
    }
}

void AskPdfSettingsDialog::resetStatuses() {
    m_serviceStatus->setText(QStringLiteral("尚未检查连接"));
    applyLabelStyle(m_serviceStatus, QString());
    m_embeddingStatus->setText(QStringLiteral("尚未检查"));
    applyLabelStyle(m_embeddingStatus, QString());
    m_chatStatus->setText(QStringLiteral("尚未检查"));
    applyLabelStyle(m_chatStatus, QString());
}

bool AskPdfSettingsDialog::validEndpoint(QString* normalized) const {
    bool ok = false;
    const QString endpoint =
        RagSettings::normalizedEndpoint(m_endpointEdit->text(), &ok);
    if (ok && normalized) {
        *normalized = endpoint;
    }
    return ok;
}

void AskPdfSettingsDialog::refreshModels() {
    QString endpoint;
    if (!validEndpoint(&endpoint)) {
        m_serviceStatus->setText(QStringLiteral(
            "地址无效，仅支持本机地址（127.0.0.1、localhost 或 ::1）"));
        applyLabelStyle(m_serviceStatus, QStringLiteral("#b42318"));
        return;
    }
    m_serviceStatus->setText(QStringLiteral("正在连接..."));
    applyLabelStyle(m_serviceStatus, QStringLiteral("#8a6d3b"));
    cancelProbes();
    beginProbes(1);
    m_visionModels.clear();
    updateVisionCapability();
    m_probe->fetchModels(endpoint);
}

void AskPdfSettingsDialog::testConnection() {
    QString endpoint;
    if (!validEndpoint(&endpoint)) {
        m_serviceStatus->setText(QStringLiteral(
            "地址无效，仅支持本机地址（127.0.0.1、localhost 或 ::1）"));
        applyLabelStyle(m_serviceStatus, QStringLiteral("#b42318"));
        return;
    }

    const QString embedModel = ModelCombo::selectedTag(m_embedCombo);
    const QString chatModel = ModelCombo::selectedTag(m_chatCombo);

    cancelProbes();
    if (!embedModel.isEmpty()) {
        m_probeQueue.append(QStringLiteral("embedding"));
    }
    if (!chatModel.isEmpty()) {
        m_probeQueue.append(QStringLiteral("chat"));
    }
    beginProbes(1 + m_probeQueue.size());

    m_serviceStatus->setText(QStringLiteral("正在连接..."));
    applyLabelStyle(m_serviceStatus, QStringLiteral("#8a6d3b"));
    if (embedModel.isEmpty()) {
        m_embeddingStatus->setText(QStringLiteral("未选择 Embedding 模型"));
        applyLabelStyle(m_embeddingStatus, QStringLiteral("#8a6d3b"));
    } else {
        m_embeddingStatus->setText(QStringLiteral("等待检查"));
        applyLabelStyle(m_embeddingStatus, QStringLiteral("#8a6d3b"));
    }
    if (chatModel.isEmpty()) {
        m_chatStatus->setText(QStringLiteral("未选择 Chat 模型"));
        applyLabelStyle(m_chatStatus, QStringLiteral("#8a6d3b"));
    } else {
        m_chatStatus->setText(QStringLiteral("等待检查"));
        applyLabelStyle(m_chatStatus, QStringLiteral("#8a6d3b"));
    }

    m_visionModels.clear();
    updateVisionCapability();
    m_probe->fetchModels(endpoint);
}

bool AskPdfSettingsDialog::resultMatchesCurrent(
    const OllamaProbe::Result& result) const {
    QString endpoint;
    if (!validEndpoint(&endpoint) ||
        RagSettings::normalizedEndpoint(result.endpoint) != endpoint) {
        return false;
    }
    if (!result.model.isEmpty() &&
        result.model != ModelCombo::selectedTag(m_embedCombo) &&
        result.model != ModelCombo::selectedTag(m_chatCombo)) {
        return false;
    }
    return true;
}

void AskPdfSettingsDialog::setStatus(QLabel* label,
                                     const OllamaProbe::Result& result,
                                     const QString& readyText) {
    switch (result.status) {
        case OllamaProbe::Status::Ready:
            label->setText(readyText);
            applyLabelStyle(label, QStringLiteral("#1a7f37"));
            break;
        case OllamaProbe::Status::Unreachable:
        case OllamaProbe::Status::Timeout:
        case OllamaProbe::Status::ModelMissing:
        case OllamaProbe::Status::Failed:
            label->setText(result.message);
            applyLabelStyle(label, QStringLiteral("#b42318"));
            break;
        case OllamaProbe::Status::Checking:
            label->setText(QStringLiteral("正在检查..."));
            applyLabelStyle(label, QStringLiteral("#8a6d3b"));
            break;
        case OllamaProbe::Status::Idle:
        default:
            label->setText(QStringLiteral("尚未检查"));
            applyLabelStyle(label, QString());
            break;
    }
}

void AskPdfSettingsDialog::onModelsFetched(const OllamaProbe::Result& result) {
    endProbe();
    QString endpoint;
    if (!validEndpoint(&endpoint) ||
        RagSettings::normalizedEndpoint(result.endpoint) != endpoint) {
        return;
    }
    m_visionModels = result.isReady() ? result.visionModels : QStringList();
    if (result.isReady()) {
        setStatus(m_serviceStatus, result, result.message);
        if (!result.models.isEmpty()) {
            m_updatingModels = true;
            ModelCombo::populate(m_embedCombo, result.embeddingModels,
                                 result.unknownModels);
            ModelCombo::populate(m_chatCombo, result.chatModels,
                                 result.unknownModels);
            m_updatingModels = false;
        }
        updateVisionCapability();
        startNextProbe();
    } else {
        updateVisionCapability();
        setStatus(m_serviceStatus, result, {});
        abortProbeQueue(QStringLiteral("未检查：服务不可用"));
    }
}

void AskPdfSettingsDialog::onEmbeddingTested(
    const OllamaProbe::Result& result) {
    endProbe();
    if (!resultMatchesCurrent(result) ||
        result.model != ModelCombo::selectedTag(m_embedCombo)) {
        return;
    }
    setStatus(m_embeddingStatus, result, result.message);
    startNextProbe();
}

void AskPdfSettingsDialog::onChatTested(const OllamaProbe::Result& result) {
    endProbe();
    if (!resultMatchesCurrent(result) ||
        result.model != ModelCombo::selectedTag(m_chatCombo)) {
        return;
    }
    setStatus(m_chatStatus, result, result.message);
}

void AskPdfSettingsDialog::saveSettings() {
    QString endpoint;
    if (!validEndpoint(&endpoint)) {
        QMessageBox::warning(
            this, QStringLiteral("地址无效"),
            QStringLiteral("请填写本机 Ollama 地址，例如 "
                           "http://127.0.0.1:11434；不支持远程主机。"));
        m_endpointEdit->setFocus();
        return;
    }

    RagSettings next = m_initial;
    next.endpoint = endpoint;
    next.embedModel = ModelCombo::selectedTag(m_embedCombo);
    next.chatModel = ModelCombo::selectedTag(m_chatCombo);
    next.answerEnabled = m_answerCheck->isChecked();
    next.hardInterceptionEnabled = m_hardInterceptionCheck->isChecked();
    next.fullDocumentModeEnabled = m_fullDocumentCheck->isChecked();
    next.graphExpansionEnabled = m_graphCheck->isChecked();
    next.queryRewriteEnabled = m_rewriteCheck->isChecked();
    next.llmQueryRewriteEnabled = m_llmRewriteCheck->isChecked();
    next.visionAttachmentEnabled = m_visionCheck->isChecked();
    next.chatVisionCapable = m_chatVisionCapable;
    next.keepAlivePolicy =
        static_cast<KeepAlivePolicy>(m_keepAliveCombo->currentData().toInt());
    next.requestTimeoutMs = m_timeoutSpin->value();
    next.gatingRulesPath = m_gatingRulesEdit->text();

    if (next.answerEnabled && next.chatModel.isEmpty()) {
        QMessageBox::warning(
            this, QStringLiteral("缺少 Chat 模型"),
            QStringLiteral("启用 AI 回答前请先选择 Chat 模型。"));
        m_chatCombo->setFocus();
        return;
    }

    // A migrated user may have a model without a version (embedding disabled
    // by the old rules). Only an explicit model choice enables the hidden
    // version, and only for a non-empty model.
    if (m_embedModelTouched && !next.embedModel.isEmpty() &&
        next.embedVersion.isEmpty()) {
        next.embedVersion = QStringLiteral("1");
    }

    next = next.normalized();
    QString error;
    if (!next.save(&error)) {
        QMessageBox::warning(this, QStringLiteral("保存失败"), error);
        return;
    }
    emit settingsApplied(next);
    accept();
}

}  // namespace Rag
