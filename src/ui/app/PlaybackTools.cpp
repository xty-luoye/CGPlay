#include "PlaybackTools.h"
#include "playback/api/IPlaybackService.h"
#include "playback/api/PlaybackServiceSignals.h"
#include "playback/api/Timecode.h"
#include "services/ai/SubtitleGenerationService.h"

#include <QAbstractListModel>
#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QPushButton>
#include <QSaveFile>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <algorithm>
#include <cmath>

namespace cgplay {
namespace {

QString clockText(qint64 seconds)
{
    return QStringLiteral("%1:%2:%3").arg(seconds/3600,2,10,QChar('0'))
        .arg(seconds/60%60,2,10,QChar('0')).arg(seconds%60,2,10,QChar('0'));
}

QString remaining(IPlaybackService* service)
{
    if (!service->isValid() || service->fps() <= 0.) return QStringLiteral("尚未打开媒体");
    const int pos = service->currentFrame();
    const int end = service->hasOutPoint() ? service->outPoint() : service->totalFrames()-1;
    const bool reverse = service->playbackState() == 2;
    const int left = reverse ? pos-(service->hasInPoint() ? service->inPoint() : 0) : end-pos;
    const auto speed = std::max(.01,std::abs(service->speedMultiplier()));
    return QStringLiteral("%1    %2    ·    %3×")
        .arg(reverse ? QStringLiteral("至起点") : QStringLiteral("至终点"),
            clockText(qCeil(std::max(0,left)/(service->fps()*speed)))).arg(speed,0,'g',3);
}

struct Entry { int frame; QString text; bool note; };
struct ReadResult { QString path; QVector<GeneratedSubtitleCue> cues; };
using Entries = QVector<Entry>;

class LineModel final : public QAbstractListModel
{
public:
    using QAbstractListModel::QAbstractListModel;
    double fps = 24.;
    Entries entries;
    QVector<int> filtered;
    int rowCount(const QModelIndex& parent={}) const override { return parent.isValid() ? 0 : int(filtered.size()); }
    const Entry* at(const QModelIndex& idx) const
    {
        return idx.isValid() && idx.row() < filtered.size() ? &entries[filtered[idx.row()]] : nullptr;
    }
    QVariant data(const QModelIndex& idx, int role) const override
    {
        const auto* row = at(idx);
        if (!row) return {};
        if (role == Qt::UserRole) return row->frame;
        if (role == Qt::UserRole+1) return row->note;
        if (role == Qt::ToolTipRole) return row->text.toHtmlEscaped();
        if (role != Qt::DisplayRole) return {};
        return formatFrameTimecode(row->frame,fps) + (row->note ? QStringLiteral("    ◆ 笔记    ") : QStringLiteral("    "))
            + row->text;
    }
    void update(const QString& query, const Entries* captions = nullptr, const Entries* notes = nullptr)
    {
        beginResetModel();
        if (captions && notes) {
            entries = *captions;
            if (!notes->isEmpty()) {
                entries += *notes;
                std::stable_sort(entries.begin(),entries.end(),[](const Entry& a,const Entry& b){return a.frame<b.frame;});
            }
        }
        filtered.clear();
        const auto terms = query.simplified().split(' ',Qt::SkipEmptyParts);
        for (int i=0;i<entries.size();++i) {
            const auto& text = entries[i].text;
            if (std::all_of(terms.begin(),terms.end(),[&](const QString& value) {
                return text.contains(value,Qt::CaseInsensitive);
            })) filtered.append(i);
        }
        endResetModel();
    }
};

class Notebook final : public QDialog
{
public:
    Notebook(QWidget* parent, std::shared_ptr<IPlaybackService> service, CurrentCaptions active)
        : QDialog(parent), playback(std::move(service)), current(std::move(active))
    {
        setObjectName(QStringLiteral("PlaybackNotebook"));
        setWindowTitle(QStringLiteral("字幕与时间笔记  ·  CGPlay"));
        setProperty("cgplay.surfaceRole",QStringLiteral("dialog"));
        resize(710,525);
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(18,16,18,16);
        layout->setSpacing(11);
        auto* head = new QHBoxLayout();
        layout->addLayout(head);
        auto label = [this](const char* name) {
            auto* v = new QLabel(this);
            v->setObjectName(QString::fromLatin1(name));
            v->setTextFormat(Qt::PlainText);
            v->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            v->setMinimumHeight(24);
            return v;
        };
        auto button = [this](QHBoxLayout* row,const char* name,const QString& label) {
            auto* b = new QPushButton(label,this);
            b->setMinimumHeight(34);
            b->setObjectName(QString::fromLatin1(name));
            b->setAutoDefault(false);
            row->addWidget(b);
            return b;
        };
        auto field = [this](QHBoxLayout* row,const char* name,const QString& hint) {
            auto* edit = new QLineEdit(this);
            edit->setPlaceholderText(hint);
            edit->setAccessibleName(hint);
            edit->setClearButtonEnabled(true);
            edit->setMinimumHeight(34);
            edit->setObjectName(QString::fromLatin1(name));
            row->addWidget(edit,1);
            return edit;
        };
        media = label("NotebookMedia");
        auto font=media->font();font.setBold(true);font.setPointSizeF(qMax(11.,font.pointSizeF()+1));
        media->setFont(font);
        head->addWidget(media,1);
        clock = new QLabel(this);
        clock->setObjectName(QStringLiteral("NotebookRemaining"));
        head->addWidget(clock);
        auto* inputs = new QHBoxLayout();
        layout->addLayout(inputs);
        search = field(inputs,"NotebookSearch",QStringLiteral("搜索字幕和笔记，空格分隔多个关键词"));
        auto* browse = button(inputs,"NotebookLoad",QStringLiteral("载入字幕…"));
        auto* sync = button(inputs,"NotebookReload",QStringLiteral("当前字幕"));
        sync->setToolTip(QStringLiteral("读取当前轨道，或查找同名的 SRT、VTT、ASS、SSA 文件"));
        info = label("NotebookInfo");
        layout->addWidget(info);
        lines = new QListView(this);
        lines->setObjectName(QStringLiteral("NotebookLines"));
        lines->setAccessibleName(QStringLiteral("字幕与时间笔记，单击或按回车跳转"));
        lines->setUniformItemSizes(true);
        lines->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        lines->setTextElideMode(Qt::ElideRight);
        lines->setEditTriggers(QAbstractItemView::NoEditTriggers);
        lines->setStyleSheet("QListView::item {padding: 9px 8px;} QListView::item:selected {background: #AB541B; color: white;}");
        model = new LineModel(this);
        lines->setModel(model);
        layout->addWidget(lines,1);
        auto* noteRow = new QHBoxLayout(); layout->addLayout(noteRow);
        note = field(noteRow,"NotebookNote",QStringLiteral("在当前帧写下一条笔记，回车记录"));
        note->setMaxLength(1000);
        auto* add = button(noteRow,"NotebookAdd",QStringLiteral("记录"));
        remove = button(noteRow,"NotebookRemove",QStringLiteral("删除笔记"));
        auto* foot = new QHBoxLayout();layout->addLayout(foot);
        message=label("NotebookStatus");
        foot->addWidget(message,1);
        save=button(foot,"NotebookExport",QStringLiteral("导出笔记…"));
        connect(search,&QLineEdit::textChanged,this,[this]{ refresh(false); });
        connect(search,&QLineEdit::returnPressed,this,[this]{
            lines->setCurrentIndex(model->index(0,0));
            jump(lines->currentIndex());
        });
        connect(browse,&QPushButton::clicked,this,[this]{
            if (path.isEmpty()) return;
            const QString file = background() ? property("automationSubtitles").toString() :
                QFileDialog::getOpenFileName(this,QStringLiteral("读取本地字幕"),QFileInfo(path).absolutePath(),
                    QStringLiteral("字幕文件 (*.srt *.vtt *.ass *.ssa)"));
            if (!file.isEmpty()) reload(file);
        });
        connect(sync,&QPushButton::clicked,this,[this]{ reload({}); });
        connect(lines,&QListView::clicked,this,[this](const QModelIndex& idx){ jump(idx); });
        connect(lines,&QListView::activated,this,[this](const QModelIndex& idx){ jump(idx); });
        connect(lines->selectionModel(),&QItemSelectionModel::currentChanged,this,[this](const QModelIndex& idx){
            const auto* entry = model->at(idx);
            remove->setEnabled(entry && entry->note);
        });
        connect(note,&QLineEdit::returnPressed,add,&QPushButton::click);
        connect(add,&QPushButton::clicked,this,[this]{
            const QString text=note->text().simplified();
            if (text.isEmpty() || !valid()) return;
            if (noteCount>=5000) { message->setText(QStringLiteral("笔记已达 5000 条，请先导出并整理"));return; }
            const int frame = playback->currentFrame();
            notes[path].append({frame,text,true});
            ++noteCount;
            note->clear(); search->clear(); refresh();
            for (int i=model->rowCount()-1;i>=0;--i) {
                const auto idx=model->index(i);
                if (model->at(idx)->frame==frame && model->at(idx)->note) {
                    lines->setCurrentIndex(idx);
                    lines->scrollTo(idx);
                    break;
                }
            }
        });
        connect(remove,&QPushButton::clicked,this,[this]{
            const auto* entry=model->at(lines->currentIndex());
            if (!entry || !entry->note || !valid()) return;
            auto& list=notes[path];
            for (int i=0;i<list.size();++i) if (list[i].frame==entry->frame && list[i].text==entry->text) {
                list.removeAt(i); --noteCount; break;
            }
            refresh();
        });
        connect(save,&QPushButton::clicked,this,[this]{ exportNotes(); });
        auto* proxy=playback->signalProxy();
        connect(proxy,&PlaybackServiceSignals::fileOpened,this,[this]{ bind(); },Qt::QueuedConnection);
        connect(proxy,&PlaybackServiceSignals::fileClosed,this,[this]{ bind(); },Qt::QueuedConnection);
        connect(proxy,&PlaybackServiceSignals::fpsChanged,this,[this]{
            if (isVisible() && valid() && playback->fps()>0 && model->fps!=playback->fps()) reload(manual.value(path));
        },Qt::QueuedConnection);
        tick.setInterval(300);
        connect(&tick,&QTimer::timeout,this,[this]{clock->setText(remaining(playback.get()));});
    }

    void present()
    {
        if (background()) {
            setAttribute(Qt::WA_DontShowOnScreen);
            setAttribute(Qt::WA_ShowWithoutActivating);
        }
        show(); bind();search->setFocus();
        if (!background()) { raise();activateWindow(); }
    }

protected:
    void hideEvent(QHideEvent* event) override { tick.stop();QDialog::hideEvent(event); }

private:
    static bool background() { return qApp->property("cgplay.automationBackground").toBool(); }
    bool valid() const { return playback->isValid() && !path.isEmpty() && playback->currentPath()==path; }
    void bind()
    {
        if (!isVisible()) return;
        const auto next=playback->isValid() ? playback->currentPath() : QString();
        if (next!=path) {
            if (!path.isEmpty() && !note->text().isEmpty()) drafts[path]=note->text();
            path=next;
            ++generation;
            note->setText(drafts.take(path));
            search->clear();captions.clear();source.clear();
        }
        clock->setText(remaining(playback.get()));
        tick.start();
        media->setText(path.isEmpty() ? QStringLiteral("请打开视频或音频") : QFileInfo(path).fileName());
        media->setToolTip(path.toHtmlEscaped());
        note->setEnabled(valid());
        if (valid()) reload(manual.value(path));
        else refresh();
    }
    void jump(const QModelIndex& idx)
    {
        const auto* entry=model->at(idx);
        if (!entry || !valid()) return;
        if (entry->frame >= playback->totalFrames()) {
            message->setText(QStringLiteral("此行超过当前媒体时长"));return;
        }
        playback->pause();
        playback->seekToFrame(entry->frame);
        message->setText(entry->text);message->setToolTip(entry->text.toHtmlEscaped());
    }
    void refresh(bool reset=true)
    {
        const auto mine = notes.value(path);
        if (reset) model->update(search->text(),&captions,&mine);
        else model->update(search->text());
        remove->setEnabled(false);
        save->setEnabled(!mine.isEmpty() && valid());
        info->setText(QStringLiteral("%1 条结果    ·    %2 条笔记    ·    %3").arg(model->rowCount()).arg(mine.size())
            .arg(source.isEmpty() ? QStringLiteral("可载入本地字幕") : source));
        message->setText(QStringLiteral("笔记按媒体区分，退出前请导出保存。"));
        message->setToolTip({});
    }
    void reload(const QString& requested)
    {
        if (!valid()) return;
        const int ticket=++generation;
        const auto opened=path;
        model->fps=playback->fps()>0 ? playback->fps() : 24.;
        if (requested.isEmpty()) {
            manual.remove(path);
            const auto active=current();
            if (!active.isEmpty()) {
                setCaptions(active,QStringLiteral("当前字幕"));
                return;
            }
        }
        refresh();
        info->setText(QStringLiteral("正在读取字幕…"));
        auto* watcher=new QFutureWatcher<ReadResult>(this);
        connect(watcher,&QFutureWatcher<ReadResult>::finished,this,[this,watcher,ticket,requested]{
            watcher->deleteLater();
            if (generation!=ticket || !valid()) return;
            const auto result=watcher->result();
            if (!requested.isEmpty() && result.cues.isEmpty()) {
                if (manual.value(path)==requested) manual.remove(path);
                refresh();
                message->setText(QStringLiteral("未读到字幕，请检查文件格式和大小（最多 12 MiB）。"));
                return;
            }
            if (!requested.isEmpty()) manual.insert(path,requested);
            setCaptions(result.cues,QFileInfo(result.path).fileName());
        });
        watcher->setFuture(QtConcurrent::run([opened,requested] {
            const QFileInfo media(opened);
            const QStringList suffixes{"srt","vtt","ass","ssa"};
            QStringList files;
            if (!requested.isEmpty()) files.append(requested);
            else for (const auto& ext:suffixes)
                files.append(media.absoluteDir().filePath(media.completeBaseName()+'.'+ext));
            for (const auto& file:files) {
                const QFileInfo info(file);
                if (!suffixes.contains(info.suffix().toLower()) || !info.isFile() ||
                    info.size()<=0 || info.size()>12*1024*1024) continue;
                // This is the local file parser. No recognition or translation job is started.
                const auto cues=SubtitleGenerationService::readSubtitleFile(file);
                if (!cues.isEmpty()) return ReadResult{file,cues};
            }
            return ReadResult{};
        }));
    }
    void setCaptions(const QVector<GeneratedSubtitleCue>& cues,const QString& label)
    {
        captions.clear();
        for (const auto& cue:cues) {
            const double frame = cue.startSeconds*model->fps;
            if (!std::isfinite(frame) || frame<0 || frame>2147483646.) continue;
            QString text=cue.sourceText.simplified();
            const auto translated=cue.translatedText.simplified();
            if (!translated.isEmpty() && text!=translated)
                text += (text.isEmpty() ? QString() : QStringLiteral("   /   ")) + translated;
            if (!text.isEmpty()) captions.append({qRound(frame),text,false});
        }
        std::stable_sort(captions.begin(),captions.end(),[](const Entry& a,const Entry& b){return a.frame<b.frame;});
        source=label;
        refresh();
    }
    void exportNotes()
    {
        if (!valid() || notes.value(path).isEmpty()) return;
        auto rows=notes.value(path);
        const auto title=QFileInfo(path).fileName();
        const double fps=model->fps;
        const QString file=background() ? property("automationNotes").toString() :
            QFileDialog::getSaveFileName(this,QStringLiteral("导出时间笔记"),title+QStringLiteral(".notes.txt"),
                QStringLiteral("文本文件 (*.txt)"));
        if (file.isEmpty()) return;
        std::stable_sort(rows.begin(),rows.end(),[](const Entry& a,const Entry& b){return a.frame<b.frame;});
        QString text=title+QStringLiteral("   ·   %1 fps\n\n").arg(fps);
        for (const auto& row:rows) text+=formatFrameTimecode(row.frame,fps)+"    "+row.text+'\n';
        const auto bytes=text.toUtf8();
        QSaveFile out(file);
        const bool ok=file.endsWith(".txt",Qt::CaseInsensitive) && out.open(QIODevice::WriteOnly) &&
            out.write(bytes)==bytes.size() && out.commit();
        message->setText(ok ? QStringLiteral("已导出 %1 条笔记").arg(rows.size()) : QStringLiteral("导出失败，请检查保存路径"));
    }

    std::shared_ptr<IPlaybackService> playback;
    CurrentCaptions current;
    QTimer tick;
    LineModel* model;
    QListView* lines;
    QLineEdit *note,*search;
    QLabel *clock,*media,*info,*message;
    QPushButton *remove,*save;
    QString path,source;
    QHash<QString,QString> manual,drafts;
    QHash<QString,Entries> notes;
    Entries captions;
    int generation=0,noteCount=0;
};

} // namespace

void installPlaybackTools(QWidget* owner,QMenu* playback,QMenu* more,
    const std::shared_ptr<IPlaybackService>& service,CurrentCaptions current)
{
    auto* notebook = new QAction(QStringLiteral("字幕与时间笔记…"),owner);
    notebook->setObjectName(QStringLiteral("OpenPlaybackNotebook"));
    QObject::connect(notebook,&QAction::triggered,owner,[owner,service,current] {
        auto* dlg=dynamic_cast<Notebook*>(owner->findChild<QDialog*>(QStringLiteral("PlaybackNotebook")));
        if (!dlg) dlg=new Notebook(owner,service,current);
        dlg->present();
    });
    auto* replay = new QMenu(QStringLiteral("重听与回看"),owner);
    replay->setObjectName(QStringLiteral("ReplayMenu"));
    auto* left=replay->addAction(QStringLiteral("播放时长"));
    left->setObjectName(QStringLiteral("TimeRemaining"));
    left->setEnabled(false);
    replay->addSeparator();
    for (int seconds:{5,10,30}) {
        auto* action = replay->addAction(QStringLiteral("回看最近 %1 秒").arg(seconds));
        action->setObjectName(QStringLiteral("Replay%1").arg(seconds));
        QObject::connect(action,&QAction::triggered,owner,[service,seconds]{
            if (!service->isValid() || service->fps()<=0.) return;
            const int first=service->hasInPoint() ? service->inPoint() : 0;
            const int target=std::max(first,service->currentFrame()-qRound(seconds*service->fps()));
            service->seekToFrame(target);
            if (service->playbackState()!=1) service->play();
        });
    }
    auto* timer = new QTimer(owner);
    timer->setObjectName(QStringLiteral("SleepPauseTimer"));
    timer->setSingleShot(true);
    timer->setTimerType(Qt::PreciseTimer);
    auto* sleep = new QMenu(QStringLiteral("定时暂停"),owner);
    sleep->setObjectName(QStringLiteral("SleepPauseMenu"));
    auto* cancel=sleep->addAction(QStringLiteral("取消计时"));
    cancel->setObjectName(QStringLiteral("SleepPauseCancel"));
    sleep->addSeparator();
    const auto update = [timer,cancel,sleep]{
        cancel->setEnabled(timer->isActive());
        sleep->setTitle(timer->isActive() ? QStringLiteral("定时暂停   ·   %1").arg(clockText((timer->remainingTime()+999)/1000))
            : QStringLiteral("定时暂停"));
    };
    for (int minutes:{15,30,60}) {
        auto* item=sleep->addAction(QStringLiteral("%1 分钟后暂停").arg(minutes));
        item->setObjectName(QStringLiteral("SleepPause%1").arg(minutes));
        QObject::connect(item,&QAction::triggered,owner,[timer,minutes,update]{
            timer->start(minutes*60000);update();
        });
    }
    QObject::connect(cancel,&QAction::triggered,owner,[timer,update]{ timer->stop();update(); });
    QObject::connect(timer,&QTimer::timeout,owner,[service,update]{
        if (service->isValid()) service->pause();
        update();
    });
    update();
    const auto onShow=[service,left,replay,update] {
        replay->setEnabled(service->isValid());
        left->setText(remaining(service.get()));
        update();
    };
    QObject::connect(replay,&QMenu::aboutToShow,owner,onShow);
    for (QMenu* menu:{playback,more}) if (menu) {
        menu->addSeparator();
        menu->addAction(notebook);
        menu->addMenu(replay);
        menu->addMenu(sleep);
        menu->addSeparator();
        QObject::connect(menu,&QMenu::aboutToShow,owner,onShow);
    }
}
} // namespace cgplay
