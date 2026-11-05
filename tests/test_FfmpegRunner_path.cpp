// FfmpegRunner::ffprobePath ユニットテスト
// プロセス起動を伴わない文字列処理（ファイル名の ffprobe.exe への置換、相対パス絶対化、空パス）のみ検証する

#include <QtTest/QtTest>
#include <QDir>
#include <QFileInfo>

#include "FfmpegRunner.h"

class TestFfmpegRunnerPath : public QObject
{
    Q_OBJECT

private slots:
    void replacesFfmpegWithFfprobe();
    void preservesSpaceInPath();
    void absolutizesRelativePath();
    void returnsEmptyForEmptyPath();
};

void TestFfmpegRunnerPath::replacesFfmpegWithFfprobe()
{
    const QString in  = "C:/x/bin/ffmpeg.exe";
    const QString out = Ffmpeg::ffprobePath(in);
    QCOMPARE(QFileInfo(out).fileName(), QString("ffprobe.exe"));
    QCOMPARE(QFileInfo(out).absolutePath(), QString("C:/x/bin"));
}

void TestFfmpegRunnerPath::preservesSpaceInPath()
{
    const QString in  = "C:/Program Files/x/ffmpeg.exe";
    const QString out = Ffmpeg::ffprobePath(in);
    QCOMPARE(QFileInfo(out).fileName(), QString("ffprobe.exe"));
    QCOMPARE(QFileInfo(out).absolutePath(), QString("C:/Program Files/x"));
}

void TestFfmpegRunnerPath::absolutizesRelativePath()
{
    // 相対パスは CWD ベースで絶対化される
    const QString in  = "ffmpeg.exe";
    const QString out = Ffmpeg::ffprobePath(in);
    QCOMPARE(QFileInfo(out).fileName(), QString("ffprobe.exe"));
    QCOMPARE(QFileInfo(out).absolutePath(),
             QDir::current().absolutePath());
}

void TestFfmpegRunnerPath::returnsEmptyForEmptyPath()
{
    // 空パスは CWD 相対の ffprobe.exe にせず空のまま返す
    QVERIFY(Ffmpeg::ffprobePath(QString()).isEmpty());
}

QTEST_GUILESS_MAIN(TestFfmpegRunnerPath)
#include "test_FfmpegRunner_path.moc"
