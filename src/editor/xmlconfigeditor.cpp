//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2025-2026 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl (ANSSI)
//

#include "xmlconfigeditor.h"

#include <comdef.h>
#include <msxml6.h>

#include <QFileDialog>
#include <QScrollbar>
#include <QTextDocument>
#include <QVBoxLayout>

#include "editor/xmlcompleter.h"
#include "editor/xmlhighlighter.h"
#include "formatter/formatter.h"
#include "utils/guard.h"
#include "utils/log.h"
#include "xmldom.h"
#include "xsdstore.h"

namespace {

// Return the index just past the first 'terminator' found from 'from', or -1 when there is none yet
qsizetype indexPast(const QString &content, qsizetype from, QStringView terminator)
{
    const qsizetype index = content.indexOf(terminator, from);
    if (index < 0)
        return -1;

    return index + terminator.size();
}

// Return the index just past the '<!DOCTYPE ...>' starting at 'from', or -1 when it is not closed yet.
// Its internal subset ('[...]') holds declarations ending with '>' that do not close it.
qsizetype indexPastDoctype(const QString &content, qsizetype from)
{
    bool inSubset = false;
    for (qsizetype i = from; i < content.size(); ++i) {
        const QChar c = content.at(i);
        if (c == u'[')
            inSubset = true;
        else if (c == u']')
            inSubset = false;
        else if (c == u'>' && !inSubset)
            return i + 1;
    }

    return -1;
}

// Return the name of the root element, the first element after the prolog: the XML declaration, the
// comments, the processing instructions and the DOCTYPE are skipped, so a header comment mentioning
// '<upload>' is not taken for the root. The text is scanned rather than parsed: detection keeps working
// while the document is typed and is not well-formed yet, only an unclosed prolog item stops it.
std::optional<QString> getConfigIdentifier(const QString &content)
{
    static const QRegularExpression elementRegex("<([a-zA-Z_:][a-zA-Z0-9_:.-]*)");

    qsizetype index = content.indexOf(u'<');
    while (index >= 0) {
        const QStringView markup = QStringView(content).mid(index);

        qsizetype next = -1;
        if (markup.startsWith(u"<?")) {
            next = indexPast(content, index + 2, u"?>");
        } else if (markup.startsWith(u"<!--")) {
            next = indexPast(content, index + 4, u"-->");
        } else if (markup.startsWith(u"<!doctype", Qt::CaseInsensitive)) {
            next = indexPastDoctype(content, index);
        } else {
            const QRegularExpressionMatch match = elementRegex.match(
                content,
                index,
                QRegularExpression::NormalMatch,
                QRegularExpression::AnchorAtOffsetMatchOption);
            if (!match.hasMatch()) {
                // A '<' that starts no name yet, as while typing: look further, as the former regex did
                index = content.indexOf(u'<', index + 1);
                continue;
            }

            return match.captured(1);
        }

        if (next < 0)
            return {};

        index = content.indexOf(u'<', next);
    }

    return {};
}

// ---------------------------------------------------------------------------
// XSD-order pre-sort helpers
// ---------------------------------------------------------------------------

using XsdDocList = std::vector<MSXML::IXMLDOMDocument3Ptr>;

// Query all nodes matching xp and return their text values (lowercased).
// Returns the first doc that yields at least one match.
QStringList xsdSelectTexts(const XsdDocList &docs, const QString &xp)
{
    const bstr_t bxp(xp.toStdWString().c_str());
    for (const auto &doc : docs) {
        if (!doc)
            continue;
        MSXML::IXMLDOMNodeListPtr list;
        if (FAILED(doc->raw_selectNodes(bxp, &list)) || !list)
            continue;
        long len = 0;
        if (FAILED(list->get_length(&len)) || len == 0)
            continue;
        QStringList result;
        for (long i = 0; i < len; ++i) {
            MSXML::IXMLDOMNodePtr node;
            if (FAILED(list->get_item(i, &node)) || !node)
                continue;
            Guard::Bstr raw;
            if (FAILED(node->get_text(raw.addressOf())) || !raw)
                continue;
            result << QString::fromWCharArray(raw.get()).toLower();
        }
        if (!result.isEmpty())
            return result;
    }
    return {};
}

// XPath predicate that matches @name case-insensitively against nameLC.
QString ciNameFilter(const QString &nameLC)
{
    return QString("[translate(@name,"
                   "'ABCDEFGHIJKLMNOPQRSTUVWXYZ','abcdefghijklmnopqrstuvwxyz')='%1']")
        .arg(nameLC);
}

// Return the xs:sequence child element names (lowercased, in XSD document order)
// for the element whose name matches elementNameLC.
// Returns an empty list if the element has no xs:sequence content model
// (xs:all, xs:choice, simpleContent, or no children).
QStringList xsdSequenceOrder(const QString &elementNameLC, const XsdDocList &docs)
{
    const QString cf = ciNameFilter(elementNameLC);

    // Build sequence names from a base XPath (a xs:complexType node).
    // Captures both direct xs:element children of xs:sequence AND xs:element
    // children of xs:choice nodes that are direct children of xs:sequence.
    // The XPath union | preserves document order, so the returned names match
    // the sequence position of each element (including those inside xs:choice).
    auto seqNames = [&](const QString &base) {
        const QString xp = QString("%1/xs:sequence/xs:element/@name"
                                   " | %1/xs:sequence/xs:choice/xs:element/@name")
                               .arg(base);
        return xsdSelectTexts(docs, xp);
    };

    // Inline xs:complexType
    {
        auto names = seqNames(QString("//xs:element%1[1]/xs:complexType").arg(cf));
        if (!names.isEmpty())
            return names;
    }

    // Named type: first resolve the @type attribute, then query that complexType
    const QStringList typeNames = xsdSelectTexts(docs, QString("//xs:element%1[1]/@type").arg(cf));
    if (!typeNames.isEmpty()) {
        auto names = seqNames(QString("//xs:complexType%1[1]").arg(ciNameFilter(typeNames.first())));
        if (!names.isEmpty())
            return names;
    }

    return {};
}

// Recursively sort an XML element's direct children to match the XSD xs:sequence
// order. Elements not listed in the sequence are moved to the end (stable).
// xs:all / xs:choice types return an empty order list and are left untouched.
void sortByXsdSequence(MSXML::IXMLDOMNodePtr node, const XsdDocList &docs)
{
    if (!node)
        return;
    MSXML::DOMNodeType nt = MSXML::NODE_INVALID;
    if (FAILED(node->get_nodeType(&nt)) || nt != MSXML::NODE_ELEMENT)
        return;

    Guard::Bstr rawName;
    if (FAILED(node->get_nodeName(rawName.addressOf())) || !rawName)
        return;
    const QString elemName = QString::fromWCharArray(rawName.get()).toLower();

    // Collect element children into a vector
    MSXML::IXMLDOMNodeListPtr children;
    if (FAILED(node->get_childNodes(&children)) || !children)
        return;
    long total = 0;
    if (FAILED(children->get_length(&total)))
        return;

    std::vector<MSXML::IXMLDOMNodePtr> elems;
    for (long i = 0; i < total; ++i) {
        MSXML::IXMLDOMNodePtr child;
        if (FAILED(children->get_item(i, &child)) || !child)
            continue;
        MSXML::DOMNodeType ct = MSXML::NODE_INVALID;
        if (FAILED(child->get_nodeType(&ct)))
            continue;
        if (ct == MSXML::NODE_ELEMENT)
            elems.push_back(child);
    }

    // Sort against the XSD sequence order (no-op when order is empty)
    const QStringList order = xsdSequenceOrder(elemName, docs);
    if (!order.isEmpty() && elems.size() > 1) {
        std::stable_sort(
            elems.begin(),
            elems.end(),
            [&](const MSXML::IXMLDOMNodePtr &a, const MSXML::IXMLDOMNodePtr &b) {
                Guard::Bstr ra, rb;
                a->get_nodeName(ra.addressOf());
                b->get_nodeName(rb.addressOf());
                const QString na = ra ? QString::fromWCharArray(ra.get()).toLower() : QString();
                const QString nb = rb ? QString::fromWCharArray(rb.get()).toLower() : QString();
                const int ia = order.indexOf(na);
                const int ib = order.indexOf(nb);
                return (ia < 0 ? order.size() : ia) < (ib < 0 ? order.size() : ib);
            });
        // Re-insert in sorted order; appendChild moves an already-present node
        for (auto &child : elems) {
            MSXML::IXMLDOMNodePtr discarded;
            node->raw_appendChild(child, &discarded);
        }
    }

    // Recurse with a fresh child list (node order may have changed above)
    MSXML::IXMLDOMNodeListPtr fresh;
    if (FAILED(node->get_childNodes(&fresh)) || !fresh)
        return;
    long newLen = 0;
    if (FAILED(fresh->get_length(&newLen)))
        return;
    for (long i = 0; i < newLen; ++i) {
        MSXML::IXMLDOMNodePtr child;
        if (FAILED(fresh->get_item(i, &child)) || !child)
            continue;
        sortByXsdSequence(child, docs);
    }
}

} // namespace

XmlConfigEditor::XmlConfigEditor(XsdStore &xsdStore, QWidget *parent)
    : TextEditWidget(parent)
    , xsdStore_(xsdStore)
    , dom_(std::make_unique<XmlDom>())
{
    validationTimer_.setSingleShot(true);
    connect(&validationTimer_, &QTimer::timeout, this, &XmlConfigEditor::validate);
    connect(
        editor_->document(),
        &QTextDocument::contentsChange,
        &editorSignals(),
        &EditorInterface::Signals::contentsChanged);

    connect(
        editor_->document(),
        &QTextDocument::contentsChange,
        this,
        [this](int position, int charsRemoved, int charsAdded) {
            if (charsRemoved > 0 || charsAdded > 0) {
                status_->clear();
                validationTimer_.start(250); // restarts if already running
            }
        });

    new XmlHighlighter(editor_->document());

    completer_ = new XmlCompleter(xsdStore_, this);
    completer_->attach(editor_);

    connect(
        this,
        &XmlConfigEditor::configIdentifierChanged,
        completer_,
        &XmlCompleter::setConfigIdentifier);

    auto *commentAction = new QAction(this);
    commentAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Slash));
    connect(commentAction, &QAction::triggered, this, &XmlConfigEditor::toggleLineComment);
    addAction(commentAction);
}

XmlConfigEditor::~XmlConfigEditor() {}

bool XmlConfigEditor::load(std::optional<QString> path)
{
    if (!path) {
        path = QFileDialog::getOpenFileName(
            this, "Open File", "", "All Files (*.*);;XML configuration file (*.xml)");
    }

    QFile file(*path);
    if (!file.open(QIODevice::ReadWrite)) {
        LOG_CRITICAL("Failed to open file (path: {})", *path);
        return false;
    }

    editor_->setPlainText(QString::fromUtf8(file.readAll()));
    path_ = path;
    return true;
}

bool XmlConfigEditor::load(const QByteArray &data, EditorFormat format)
{
    if (format != EditorFormat::XmlConfiguration && format != EditorFormat::Unspecified) {
        return false;
    }

    editor_->setPlainText(QString::fromUtf8(data));
    return true;
}

bool XmlConfigEditor::save()
{
    auto path = path_;
    if (!path) {
        return saveAs();
    }

    if (!saveToFile(*path)) {
        return false;
    }

    return true;
}

bool XmlConfigEditor::saveAs()
{
    auto path = QFileDialog::getSaveFileName(
        this, "Save file", "", QString("File (*.xml);; All Files (*.*)"));
    if (path.isEmpty()) {
        return false;
    }

    if (!saveToFile(path)) {
        return false;
    }

    return true;
}

std::expected<QByteArray, std::error_code> XmlConfigEditor::content() const
{
    return editor_->toPlainText().toUtf8();
}

bool XmlConfigEditor::saveToFile(QString path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        LOG_CRITICAL("Failed to open file to save (path: {})", path);
        return false;
    }

    auto data = editor_->toPlainText().toUtf8();
    if (file.write(data) != data.size()) {
        return false;
    }

    path_ = path;
    emit editorSignals().fileSaved(path);
    return true;
}

std::optional<QString> XmlConfigEditor::path() const
{
    return path_;
}

std::optional<QString> XmlConfigEditor::getConfigIdentifier()
{
    return configIdentifier_;
}

void XmlConfigEditor::validate()
{
    QString content = editor_->toPlainText().toLower();

    auto id = ::getConfigIdentifier(content);
    if (!id) {
        status_->setText("Configuration identifier not found", StatusType::Error);
        return;
    }

    auto xsd = xsdStore_.get(*id);
    if (!xsd) {
        status_->setText(QString("Missing schema for '%1'").arg(*id), StatusType::Error);
        return;
    }

    if (*id != configIdentifier_) {
        configIdentifier_ = *id;
        emit configIdentifierChanged(*id);
    }

    auto document = dom_->loadFromBuffer(content);
    if (!document) {
        status_->setText(document.error(), StatusType::Error);
        return;
    }

    auto xml = document.value();

    // Build a list of XSD documents to drive the sort.
    XsdDocList xsdDocs;
    if (auto d = xsdStore_.get(*id))
        xsdDocs.push_back(*d);
    if (auto common = xsdStore_.getCommonDocument())
        xsdDocs.push_back(common);

    // Pre-sort child elements to match the XSD xs:sequence order before
    // passing the document to MSXML6. This lets the user write elements in
    // any order without triggering sequence-order validation errors.
    // Only the in-memory DOM is modified; the editor text is not touched.
    if (!xsdDocs.empty()) {
        MSXML::IXMLDOMElementPtr rootElem;
        if (SUCCEEDED(xml->get_documentElement(&rootElem)) && rootElem) {
            // IXMLDOMElement inherits IXMLDOMNode - safe static upcast
            MSXML::IXMLDOMNodePtr rootNode(
                static_cast<MSXML::IXMLDOMNode *>(rootElem.GetInterfacePtr()));
            sortByXsdSequence(rootNode, xsdDocs);
        }
    }

    auto schema = xsdStore_.getNormalizedSchema();
    if (!schema) {
        status_->setText("No schema available", StatusType::Error);
        return;
    }

    HRESULT hr = xml->putref_schemas(variant_t(schema));
    if (FAILED(hr)) {
        status_->setText("Cannot use schema", StatusType::Error);
        return;
    }

    MSXML::IXMLDOMParseErrorPtr parseError;
    hr = xml->raw_validate(&parseError);
    if (FAILED(hr)) {
        if (parseError) {
            status_->setText(parseError, StatusType::Error);
        } else {
            status_->setText("Unknown issue", StatusType::Error);
        }
    } else if (hr == S_FALSE) {
        if (parseError) {
            status_->setText(parseError, StatusType::Warning);
        } else {
            status_->setText("Unknown issue", StatusType::Warning);
        }
    } else {
        status_->setText("Validated with schema", StatusType::Success);
    }
}

void XmlConfigEditor::toggleLineComment()
{
    auto cursor = editor_->textCursor();

    // Work on the current line if there is no selection
    if (!cursor.hasSelection()) {
        cursor.movePosition(QTextCursor::StartOfBlock);
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
    }

    int start = cursor.selectionStart();
    int end = cursor.selectionEnd();

    // Select full lines: move selection start to the beginning of its block
    // and selection end to the end of its block
    QTextCursor selCursor(editor_->document());
    selCursor.setPosition(start);
    selCursor.movePosition(QTextCursor::StartOfBlock);
    int blockStart = selCursor.position();

    selCursor.setPosition(end);
    if (selCursor.atBlockStart() && end > start)
        selCursor.movePosition(QTextCursor::PreviousBlock);
    selCursor.movePosition(QTextCursor::EndOfBlock);
    int blockEnd = selCursor.position();

    // Extract the selected text
    QTextCursor rangeCursor(editor_->document());
    rangeCursor.setPosition(blockStart);
    rangeCursor.setPosition(blockEnd, QTextCursor::KeepAnchor);
    QString selectedText = rangeCursor.selectedText();
    // QTextCursor uses U+2029 (paragraph separator) instead of '\n'
    selectedText.replace(QChar(0x2029), QChar('\n'));

    cursor.beginEditBlock();

    rangeCursor.setPosition(blockStart);
    rangeCursor.setPosition(blockEnd, QTextCursor::KeepAnchor);

    if (selectedText.startsWith(QStringLiteral("<!--"))
        && selectedText.endsWith(QStringLiteral("-->"))) {
        // Uncomment: remove leading <!-- and trailing -->
        QString uncommented = selectedText.mid(4, selectedText.length() - 7);
        rangeCursor.insertText(uncommented);
    } else {
        // Comment: wrap the whole selection in <!-- ... -->
        rangeCursor.insertText(QStringLiteral("<!--") + selectedText + QStringLiteral("-->"));
    }

    cursor.endEditBlock();
}
