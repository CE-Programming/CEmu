#include "sendinghandler.h"
#include "utils.h"
#include "emuthread.h"
#include "../../core/link.h"
#include "archive/extractor.h"

#include <QtWidgets/QMessageBox>
#include <QtWidgets/QApplication>
#include <QtWidgets/QToolButton>
#include <QtCore/QFileInfo>
#include <QtCore/QMimeData>
#include <QtGui/QDragEnterEvent>

SendingHandler *sendingHandler = Q_NULLPTR;

static const QStringList valid_suffixes = { QStringLiteral("8xp"),
                                            QStringLiteral("8xv"),
                                            QStringLiteral("8xl"),
                                            QStringLiteral("8xn"),
                                            QStringLiteral("8xm"),
                                            QStringLiteral("8xy"),
                                            QStringLiteral("8xg"),
                                            QStringLiteral("8xs"),
                                            QStringLiteral("8xd"),
                                            QStringLiteral("8xw"),
                                            QStringLiteral("8xc"),
                                            QStringLiteral("8xz"),
                                            QStringLiteral("8xt"),
                                            QStringLiteral("8ca"),
                                            QStringLiteral("8cg"),
                                            QStringLiteral("8ci"),
                                            QStringLiteral("8ek"),
                                            QStringLiteral("8yu"),
                                            QStringLiteral("8eu"),
                                            QStringLiteral("8pu"),
                                          };

static inline bool pathHasBundleExtension(const QString& filepath) {
    return filepath.endsWith("b84", Qt::CaseInsensitive) || filepath.endsWith("b83", Qt::CaseInsensitive);
}

static QStringList bundleList;
static bool isValidFile(const char *name) {
    const QString npath(name);
    foreach (const QString &str, valid_suffixes) {
        if (npath.endsWith(str, Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}
static void addExtractedFile(const char *path) {
    bundleList.append(path);
}

QStringList SendingHandler::getValidFilesFromArchive(const QString& archivePath) const {
    if (!m_tempDir.isValid()) {
        QMessageBox::critical(Q_NULLPTR, tr("Transfer error"), tr("Could not create the temporary directory to extract the archive.\nFile: ") + archivePath);
        return {};
    }

    bundleList.clear();
    // Resolve trusted system aliases such as /var on macOS before checking archive paths.
    const QString tempPath = QFileInfo(m_tempDir.path()).canonicalFilePath();
    if (tempPath.isEmpty() || !extractor(archivePath.toStdString().c_str(), tempPath.toStdString().c_str(), isValidFile, addExtractedFile)) {
        bundleList.clear();
        QMessageBox::critical(Q_NULLPTR, tr("Transfer error"), tr("Could not extract the archive.\nFile: ") + archivePath);
        return {};
    }
    // TODO: check bundleList size, alert if 0
    return bundleList;
}

SendingHandler::SendingHandler(QObject *parent, QPushButton *cancelBtn, QProgressBar *bar, QTableWidget *table) : QObject{parent} {
    m_progressBar = bar;
    m_btnCancelTransfer = cancelBtn;
    m_table = table;

    bar->setMinimum(0);
    bar->setMinimumWidth(0);
    bar->setMaximumWidth(200);
    bar->setTextVisible(false);
    bar->setValue(0);
    bar->setVisible(false);
    m_btnCancelTransfer->setVisible(false);
    m_iconSend.addPixmap(QPixmap(":/icons/resources/icons/variables.png"));
    m_iconCheck.addPixmap(QPixmap(":/icons/resources/icons/check.png"));
    m_btnCancelTransfer->setIcon(QIcon(QPixmap(":/icons/resources/icons/exit.png")));
    m_iconCheckGray.addPixmap(QPixmap(":/icons/resources/icons/checkgray.png"));

    connect(m_btnCancelTransfer, &QPushButton::clicked, this, &SendingHandler::cancelTransfer);
}

SendingHandler::~SendingHandler() {
    removeTemporaryFiles();
}

void SendingHandler::dropOccured(QDropEvent *e, int location) {
    if (guiSend || guiDebug) {
        e->ignore();
        return;
    }

    const QMimeData* mime_data = e->mimeData();
    if (!mime_data->hasUrls()) {
        return;
    }

    QStringList files;
    for(auto &&url : mime_data->urls()) {
        const QString filePath = url.toLocalFile();
        files.append(filePath);
    }

    sendFiles(files, location);
}

void SendingHandler::resendSelected() {
    QStringList files;

    for (int row = 0; row < m_table->rowCount(); row++) {
        if (static_cast<QAbstractButton *>(m_table->cellWidget(row, RECENT_SELECT_COL))->isChecked()) {
            files.append(m_table->item(row, RECENT_PATH_COL)->text());
        }
    }

    sendFiles(files, LINK_FILE);
}

void SendingHandler::resendPressed() {
    QStringList files;

    for (int row = 0; row < m_table->rowCount(); row++){
        if (sender() == m_table->cellWidget(row, RECENT_RESEND_COL)) {
            files.append(m_table->item(row, RECENT_PATH_COL)->text());
            break;
        }
    }

    sendFiles(files, LINK_FILE);
}

void SendingHandler::removeRow() const {
    for (int row = 0; row < m_table->rowCount(); row++){
        if (sender() == m_table->cellWidget(row, RECENT_REMOVE_COL)) {
            m_table->removeRow(row);
            break;
        }
    }
}

bool SendingHandler::dragOccured(QDragEnterEvent *e) {
    if (guiSend || guiDebug) {
        e->ignore();
        return false;
    }

    for (QUrl &url : e->mimeData()->urls()) {
        QFileInfo file(url.fileName());
        QString fileExtension = file.suffix().toLower();
        if (!pathHasBundleExtension(fileExtension) && !valid_suffixes.contains(fileExtension)) {
            e->ignore();
            return false;
        }
    }

    e->accept();
    return true;
}

void SendingHandler::linkProgress(int value, int total) {
    emit transferProgress(value, total);
    bool success = false;
    if (total) {
        if (m_progressBar) {
            m_progressBar->setMaximum(total);
            m_progressBar->setValue(value);
        }
        if (value != total) {
            return;
        }
        success = true;
    } else {
        switch (value) {
            default:
                QMessageBox::warning(Q_NULLPTR, QObject::tr("Transfer issue"), QObject::tr("Transfer issue, see console for information."));
                break;
        }
    }
    guiDelay(100);
    if (m_progressBar) {
        m_progressBar->setVisible(false);
        m_btnCancelTransfer->setVisible(false);
        m_progressBar->setValue(0);
    }
    guiSend = false;
    removeTemporaryFiles();
    // Make the new labels available to transfer-complete Lua hooks.
    if (success && m_sendEquates && !m_pendingPrograms.isEmpty()) {
        emit loadProgramSymbols(m_pendingPrograms);
    }
    m_pendingPrograms.clear();
    emit sendCompleted(success);
    emit sendFinished();
}

void SendingHandler::removeTemporaryFiles() {
    foreach (const QString &fileName, m_temporaryFiles) {
        QFile::remove(fileName);
    }
    m_temporaryFiles.clear();
}

void SendingHandler::addFile(const QString &file, bool select) {
    int j, rows = m_table->rowCount();

    for (j = 0; j < rows; j++) {
        if (!m_table->item(j, RECENT_PATH_COL)->text().compare(file, Qt::CaseInsensitive)) {
            return;
        }
    }

    m_table->setSortingEnabled(false);

    m_table->setRowCount(rows + 1);
    QTableWidgetItem *remove = new QTableWidgetItem;
    QTableWidgetItem *resend = new QTableWidgetItem;
    QTableWidgetItem *selected = new QTableWidgetItem;
    QTableWidgetItem *path = new QTableWidgetItem(file);

    QIcon removeIcon(QPixmap(QStringLiteral(":/icons/resources/icons/exit.png")));
    QToolButton *btnRemove = new QToolButton;
    btnRemove->setIcon(removeIcon);

    QToolButton *btnResend = new QToolButton;
    btnResend->setIcon(m_iconSend);

    QToolButton *btnSelect = new QToolButton;
    btnSelect->setIcon(select ? m_iconCheck : m_iconCheckGray);
    btnSelect->setCheckable(true);
    btnSelect->setChecked(select);

    connect(btnResend, &QToolButton::clicked, this, &SendingHandler::resendPressed);
    connect(btnRemove, &QToolButton::clicked, this, &SendingHandler::removeRow);
    connect(btnSelect, &QToolButton::clicked, [this, btnSelect](bool checked) { btnSelect->setIcon(checked ? m_iconCheck : m_iconCheckGray); });

    m_table->setItem(rows, RECENT_REMOVE_COL, remove);
    m_table->setItem(rows, RECENT_RESEND_COL, resend);
    m_table->setItem(rows, RECENT_SELECT_COL, selected);
    m_table->setItem(rows, RECENT_PATH_COL, path);
    m_table->setCellWidget(rows, RECENT_REMOVE_COL, btnRemove);
    m_table->setCellWidget(rows, RECENT_RESEND_COL, btnResend);
    m_table->setCellWidget(rows, RECENT_SELECT_COL, btnSelect);

    m_table->setVisible(false);
    m_table->resizeColumnsToContents();
    m_table->setVisible(true);
    m_table->setSortingEnabled(true);
}

void SendingHandler::sendFiles(const QStringList &fileNames, int location) {
    sendFiles(fileNames, location, true, false);
}

bool SendingHandler::sendFile(const QString &fileName, int location) {
    return sendFiles({fileName}, location, true, false);
}

void SendingHandler::requestCancel() {
    emit cancelTransfer();
}

bool SendingHandler::sendTemporaryFiles(const QStringList &fileNames, int location) {
    return sendFiles(fileNames, location, false, true);
}

bool SendingHandler::sendFiles(const QStringList &fileNames, int location, bool addToRecent, bool removeAfterSend) {
    QStringList list = fileNames;

    if (guiSend || guiDebug || !list.size()) {
        if (removeAfterSend) {
            foreach (const QString &fileName, fileNames) {
                QFile::remove(fileName);
            }
        }
        return false;
    }

    guiSend = true;
    m_pendingPrograms.clear();
    m_temporaryFiles = removeAfterSend ? fileNames : QStringList{};

    foreach(const QString &fileName, fileNames) {
        if (m_sendEquates && !removeAfterSend && fileName.endsWith(QStringLiteral(".8xp"), Qt::CaseInsensitive)) {
            m_pendingPrograms.append(fileName);
        }
        if (addToRecent) {
            addFile(fileName, true);
        }
        if (pathHasBundleExtension(fileName)) {
            list.removeOne(fileName);
            list.append(getValidFilesFromArchive(fileName));
        }
    }

    if (list.isEmpty()) {
        guiSend = false;
        m_pendingPrograms.clear();
        removeTemporaryFiles();
        return false;
    }

    if (m_progressBar) {
        m_progressBar->setVisible(true);
        m_btnCancelTransfer->setVisible(true);
        m_progressBar->setMaximum(list.size());
    }

    emit send(list, location);
    return true;
}

void SendingHandler::setLoadEquates(bool state) {
    m_sendEquates = state;
}
