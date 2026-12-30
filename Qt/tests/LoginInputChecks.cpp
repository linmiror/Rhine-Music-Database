#include "Engine.h"
#include "FrameProfiler.h"
#include "NativeApplication.h"
#include "ProviderRegistry.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickView>
#include <QThread>

static QRectF loginHit(const NativeHud &hud, const QString &action, const QString &label = {}) {
    for (const auto &value : hud.hits) {
        const auto h = value.toObject();
        if (h["action"] == action && (label.isEmpty() || h["label"] == label)) {
            return QRectF(h["x"].toDouble(), h["y"].toDouble(), h["width"].toDouble(),
                          h["height"].toDouble());
        }
    }
    return {};
}

static bool waitFor(auto predicate) {
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < 3000) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }
    return predicate();
}

static void key(QQuickView &view, int code, const QString &text = {}) {
    for (auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
        QKeyEvent event(type, code, Qt::NoModifier, text);
        QCoreApplication::sendEvent(&view, &event);
    }
}

static bool showOverlay(QQuickView &view, Engine &engine, FrameProfiler &profiler, const QSize &size) {
    view.rootContext()->setContextProperty("profiler", &profiler);
    view.rootContext()->setContextProperty("rhineFontFamily", QGuiApplication::font().family());
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.resize(size);
    view.rootContext()->setContextProperty("rhine", &engine);
    view.loadFromModule("RhineMusic", "Overlay");
    if (!view.rootObject()) {
        return false;
    }
    view.show();
    view.requestActivate();
    QCoreApplication::processEvents();
    return true;
}

// 手机号与横屏歌单共用 accountField，必须经真实 Overlay 检查旋转交接和最终写入参数。
bool runPlaylistInputChecks(const QString &root) {
    Engine engine(root, true);
    auto &music = engine.app->music;
    auto &hud = engine.app->hud;
    const QJsonObject management{{"createPlaylist", true}};
    const QJsonObject manifest{{"id", "rymusic"},
                               {"display", QJsonObject{{"name", "RYMusic"}}},
                               {"operations", QJsonObject{{"mutate", true}}},
                               {"capabilities", QJsonObject{{"playlistManagement", management}}},
                               {"library", QJsonObject{{"playlistNameMaxLength", 60}}}};
    ProviderRegistry::instance().load(root, {QJsonObject{{"manifest", manifest}}});
    music.provider = music.api.provider = "rymusic";
    engine.host.setProvider(music.provider);
    music.uid = "42";
    QJsonArray submitted;
    engine.host.fixture = [&](const QString &route, const QJsonObject &params) {
        if (route == "/native/rymusic/mutate") {
            submitted = params["args"].toArray();
        }
        return QJsonObject{{"body", QJsonObject{{"code", 400}}}};
    };

    const QSize portrait(393, 852);
    engine.resize(portrait.width(), portrait.height());
    engine.scene.setMode("archive");
    hud.reduced = true;
    engine.step(2.);
    hud.action("music:create-playlist");
    engine.step(2.1);
    FrameProfiler profiler(&engine);
    QQuickView view;
    if (!showOverlay(view, engine, profiler, portrait)) {
        return false;
    }
    auto *field = view.rootObject()->findChild<QQuickItem *>("playlistName");
    auto *account = view.rootObject()->findChild<QQuickItem *>("accountField");
    if (!field || !field->hasActiveFocus() || !account || account->isVisible()) {
        qCritical() << "Missing portrait playlist input";
        return false;
    }
    // 60 个码点占 119 个 UTF-16 单元，第 100 个单元恰好位于代理对中间。
    const auto name = QStringLiteral("a") + QStringLiteral("🌙").repeated(59);
    QInputMethodEvent input;
    input.setCommitString(name);
    QCoreApplication::sendEvent(&view, &input);
    if (field->property("text") != name) {
        qCritical() << "Portrait input lost Unicode characters";
        return false;
    }
    view.resize(portrait.transposed());
    engine.resize(view.width(), view.height());
    engine.step(2.2);
    QCoreApplication::processEvents();
    if (!account->hasActiveFocus() || account->property("text") != name) {
        qCritical() << "Playlist draft lost on rotation" << account->property("text").toString().size();
        return false;
    }
    key(view, Qt::Key_X, "x");
    key(view, Qt::Key_Return);
    if (hud.formError.isEmpty() || music.writeLoading || !submitted.isEmpty()) {
        qCritical() << "Landscape accepted more than 60 code points";
        return false;
    }
    key(view, Qt::Key_Backspace);
    key(view, Qt::Key_Return);
    if (!waitFor([&] { return !submitted.isEmpty(); }) ||
        submitted != QJsonArray{"/playlist/create", QJsonObject{{"name", name}}}) {
        qCritical() << "Landscape submission changed the playlist name" << submitted;
        return false;
    }
    return true;
}

static bool checkLoginInput(const QString &root, const QString &method, const QSize &size) {
    Engine engine(root, true);
    auto &music = engine.app->music;
    auto &hud = engine.app->hud;
    const QJsonArray variants{QJsonObject{{"id", "intl"}, {"label", "国际版"}},
                              QJsonObject{{"id", "cn"}, {"label", "国内版"}}};
    const QJsonArray methods{QJsonObject{{"id", "qr"}, {"type", "qr"}},
                             QJsonObject{{"id", "yt-device"}, {"type", "qr"}},
                             QJsonObject{{"id", method}, {"type", "sms"}}};
    const QJsonObject manifest{{"id", "rymusic"},
                               {"display", QJsonObject{{"name", "RYMusic"}}},
                               {"capabilities", QJsonObject{}},
                               {"credentials", QJsonObject{{"variants", variants}}},
                               {"login", QJsonObject{{"methods", methods}}}};
    ProviderRegistry::instance().load(root, {QJsonObject{{"manifest", manifest}}});
    QJsonArray sent, submitted;
    engine.host.fixture = [&](const QString &route, const QJsonObject &params) {
        if (route == "/native/rymusic/loginSms") {
            sent = params["args"].toArray();
            return QJsonObject{{"body", QJsonObject{{"code", 200}, {"data", true}}}};
        }
        if (route == "/native/rymusic/loginSubmit") {
            submitted = params["args"].toArray();
        }
        return QJsonObject{{"body", QJsonObject{{"code", 400}}}};
    };
    music.provider = "rymusic";
    music.api.provider = music.provider;
    engine.host.setProvider(music.provider);
    music.providerVariant = "intl";
    music.loginMethod = "yt-device";
    engine.resize(size.width(), size.height());
    engine.scene.setMode("archive");
    hud.reduced = true;
    hud.openModal("login");
    engine.step(2.);
    const auto sms = loginHit(hud, "music:login-method:" + method);
    if (size.width() > size.height()) {
        const auto variant = loginHit(hud, "music:variant:intl");
        const auto other = loginHit(hud, "music:variant:cn");
        const auto qr = loginHit(hud, "music:login-method:qr");
        const auto device = loginHit(hud, "music:login-method:yt-device");
        if (variant.isEmpty() || other.isEmpty() || qr.isEmpty() || device.isEmpty() || sms.isEmpty() ||
            variant.top() != other.top() || qr.top() != device.top() || qr.top() != sms.top() ||
            qMax(variant.bottom(), other.bottom()) > qr.top() || loginHit(hud, "music:qr").isEmpty()) {
            qCritical() << "Missing or overlapping login rows or custom QR action" << variant << other << qr
                        << device << sms;
            return false;
        }

        for (const auto &entry : hud.commands) {
            const auto command = entry.toArray();
            if (command.size() >= 2 && command.at(0) == "text" && command.at(1) == "手机号码（中国大陆）") {
                qCritical() << "Custom QR method displayed a phone prompt";
                return false;
            }
        }
    }

    FrameProfiler profiler(&engine);
    QQuickView view;
    if (!showOverlay(view, engine, profiler, size)) {
        return false;
    }
    auto *account = view.rootObject()->findChild<QQuickItem *>("accountField");
    auto *captcha = view.rootObject()->findChild<QQuickItem *>("captchaField");
    if (!account || !captcha || account->isVisible() || captcha->isVisible()) {
        qCritical() << "Unexpected input fields on device QR panel";
        return false;
    }
    const auto click = [&](QPointF point) {
        for (auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            QMouseEvent event(type, point, view.mapToGlobal(point.toPoint()), Qt::LeftButton,
                              type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,
                              Qt::NoModifier);
            QCoreApplication::sendEvent(&view, &event);
        }
    };
    if (sms.isEmpty()) {
        qCritical() << "Missing SMS action" << size;
        return false;
    }
    click(sms.center() * view.rootObject()->property("stageScale").toDouble());
    engine.step(2.1);
    if (account->parentItem()->opacity() <= 0 || !account->isVisible() || !captcha->isVisible() ||
        !account->hasActiveFocus() || account->width() <= 0 || captcha->width() <= 0 ||
        account->y() + account->height() > captcha->y()) {
        qCritical() << "SMS inputs missing or unfocused" << music.loginMethod << account << captcha;
        return false;
    }
    const auto typeDigits = [&](const QString &digits) {
        for (const auto digit : digits) {
            key(view, digit.unicode(), QString(digit));
        }
    };
    const QString phone = "13800000000", code = "012345";
    click(account->mapToScene(account->boundingRect().center()));
    typeDigits(phone + "9"); // 歌单输入不限制 UTF-16 长度，手机号仍只能输入 11 位。
    if (account->property("text") != phone) {
        qCritical() << "Phone keyboard input failed";
        return false;
    }
    click(account->mapToScene(QPointF(account->width() + 30, account->height() / 2)));
    if (!waitFor([&] { return !music.accountLoading && sent == QJsonArray{phone}; })) {
        qCritical() << "Send SMS did not receive the typed phone number";
        return false;
    }
    engine.step(2.2);
    if (method == "phone") {
        key(view, Qt::Key_Return);
    } else {
        click(captcha->mapToScene(captcha->boundingRect().center()));
    }
    typeDigits(code);
    if (!captcha->hasActiveFocus() || captcha->property("text") != code ||
        account->property("text") != phone) {
        qCritical() << "Captcha input or phone retention failed";
        return false;
    }
    key(view, Qt::Key_Return);
    if (!waitFor([&] { return submitted == QJsonArray{phone, code}; }) ||
        !captcha->property("text").toString().isEmpty()) {
        qCritical() << "SMS submission or captcha clearing failed";
        return false;
    }
    return true;
}

bool runIssue271ShellChecks(const QString &root);

static bool checkLoginDeviceNotice(const QString &root) {
    Engine engine(root, true);
    auto &music = engine.app->music;
    auto &hud = engine.app->hud;
    const QString notice =
        QStringLiteral("测试账号仅允许本人 7 天内在最多 5 台设备上登录，如登录失败，请在设备管理中删除无用设备。");
    const QJsonArray methods{QJsonObject{{"id", "qr"}, {"type", "qr"}, {"label", "二维码登录"}},
                             QJsonObject{{"id", "phone"}, {"type", "sms"}, {"label", "手机号登录"}}};
    const QJsonObject withNotice{
        {"id", "notice-provider"},
        {"display", QJsonObject{{"name", "NoticeProvider"}}},
        {"capabilities", QJsonObject{{"login", true}}},
        {"strings", QJsonObject{{"deviceNotice", notice}}},
        {"login", QJsonObject{{"methods", methods}}}};
    const QJsonObject withoutNotice{
        {"id", "plain-provider"},
        {"display", QJsonObject{{"name", "PlainProvider"}}},
        {"capabilities", QJsonObject{{"login", true}}},
        {"login", QJsonObject{{"methods", methods}}}};
    auto longNotice = withNotice;
    longNotice["id"] = "long-notice";
    longNotice["strings"] = QJsonObject{{"deviceNotice", "提示1\n提示2\n提示3\n提示4\n提示5\n提示6\n提示7\n提示8"}};
    auto stacked = withNotice;
    stacked["id"] = "stacked-notice";
    stacked["variants"] = QJsonArray{QJsonObject{{"id", "cn"}, {"label", "国内版"}}};
    stacked["strings"] = QJsonObject{{"deviceNotice", "提示1\n提示2\n提示3\n提示4"}};
    ProviderRegistry::instance().load(root, {QJsonObject{{"manifest", withNotice}},
                                             QJsonObject{{"manifest", stacked}},
                                             QJsonObject{{"manifest", withoutNotice}},
                                             QJsonObject{{"manifest", longNotice}}});
    engine.host.fixture = [](const QString &, const QJsonObject &) {
        return QJsonObject{{"body", QJsonObject{{"code", 200}}}};
    };

    const auto findTexts = [&](const QString &needle) {
        QVector<double> ys;
        for (const auto &entry : hud.commands) {
            const auto command = entry.toArray();
            if (command.size() >= 4 && command.at(0) == "text" &&
                command.at(1).toString().contains(needle)) {
                ys.append(command.at(3).toDouble());
            }
        }
        return ys;
    };

    const auto allText = [&]() {
        QStringList pieces;
        for (const auto &entry : hud.commands) {
            const auto command = entry.toArray();
            if (command.size() >= 2 && command.at(0) == "text") {
                pieces.append(command.at(1).toString());
            }
        }
        return pieces;
    };

    double stepTime = 2.;
    auto openProvider = [&](const QString &provider, const QString &method, const QSize &size,
                            const QString &status) {
        music.provider = provider;
        music.api.provider = provider;
        engine.host.setProvider(provider);
        music.loginMethod = method;
        music.loginStatus = status;
        engine.resize(size.width(), size.height());
        engine.scene.setMode("archive");
        hud.reduced = true;
        hud.openModal("login");
        stepTime += 0.1;
        engine.step(stepTime);
    };

    // 桌面端：扫码分支继续显示 deviceNotice
    openProvider("notice-provider", "qr", {960, 540}, QStringLiteral("请扫码登录"));
    if (!allText().join(QString()).contains(QStringLiteral("5 台设备"))) {
        qCritical() << "Missing deviceNotice on QR login panel" << allText();
        return false;
    }

    // 桌面端：手机号验证码分支在「按 ENTER 登录」与状态行之间显示 deviceNotice
    openProvider("notice-provider", "phone", {960, 540}, QStringLiteral("请输入短信验证码"));
    const auto enterYs = findTexts(QStringLiteral("按 ENTER 登录"));
    const auto noticeYs = findTexts(QStringLiteral("5 台设备"));
    const auto statusYs = findTexts(QStringLiteral("请输入短信验证码"));
    if (enterYs.isEmpty() || noticeYs.isEmpty() || statusYs.isEmpty()) {
        qCritical() << "Missing SMS login text elements" << enterYs << noticeYs << statusYs << allText();
        return false;
    }
    if (noticeYs.first() <= enterYs.first() + 12. || noticeYs.last() + 13. >= statusYs.first()) {
        qCritical() << "SMS deviceNotice overlaps enter hint or status line" << enterYs << noticeYs
                    << statusYs;
        return false;
    }

    for (const auto &scale : {"100", "130"}) {
        engine.host.preferenceChanged("text-scale", scale);
        openProvider("long-notice", "phone", {960, 540}, "验证码错误");
        const auto status = findTexts("验证码错误");
        const auto skip = loginHit(hud, "close-modal", "本轮跳过账号验证");
        if (status.isEmpty() || skip.isEmpty() || status.first() + 26 > skip.top()) {
            qCritical() << "SMS status overlaps skip button" << scale << status << skip;
            return false;
        }
        if (findTexts("提示1").isEmpty() || loginHit(hud, "login-notice:next").isEmpty()) {
            qCritical() << "Missing first SMS notice page or navigation" << allText();
            return false;
        }
        hud.action("login-notice:next");
        stepTime += 0.1;
        engine.step(stepTime);
        const auto last = findTexts("提示8");
        if (last.isEmpty() || last.first() + 18 > status.first()) {
            qCritical() << "Last SMS notice line missing or overlaps status" << last << status;
            return false;
        }
    }

    engine.host.preferenceChanged("text-scale", "130");
    for (const auto &provider : {"stacked-notice", "long-notice"}) {
        openProvider(provider, "qr", {960, 540}, "请扫码登录");
        const auto last = findTexts("提示4");
        const auto status = findTexts("请扫码登录");
        const auto retry = loginHit(hud, "music:qr");
        const auto skip = loginHit(hud, "close-modal", "本轮跳过账号验证");
        if (last.isEmpty() || status.isEmpty() || retry.isEmpty() || skip.isEmpty() ||
            last.first() + 23 > status.first() || status.first() + 26 > retry.top() ||
            retry.bottom() >= skip.top()) {
            qCritical() << "QR notice overlaps status or buttons" << provider << last << status
                        << retry << skip;
            return false;
        }
        if (music.provider == "long-notice") {
            hud.action("login-notice:next");
            stepTime += 0.1;
            engine.step(stepTime);
            if (findTexts("提示8").isEmpty() || !findTexts("提示1").isEmpty()) {
                qCritical() << "QR notice did not advance" << allText();
                return false;
            }
        }
    }
    engine.host.preferenceChanged("text-scale", "100");

    // 移动端 / 窄屏：手机号验证码分支通过语义内容端口同样显示 deviceNotice
    openProvider("notice-provider", "phone", {393, 852}, QStringLiteral("请输入短信验证码"));
    if (!allText().join(QString()).contains(QStringLiteral("5 台设备"))) {
        qCritical() << "Missing deviceNotice on compact SMS login panel" << allText();
        return false;
    }

    // 引导页内嵌登录：手机号验证码分支同样向 QML 暴露 deviceNotice
    hud.closeModal();
    engine.resize(960, 540);
    stepTime += 0.5;
    engine.step(stepTime);
    hud.action("onboarding:open");
    hud.action("onboarding:platform");
    hud.action("music:login");
    hud.action("music:login-method:phone");
    stepTime += 0.1;
    engine.step(stepTime);
    const auto onboardingLogin = hud.state()["onboarding"].toObject()["login"].toObject();
    if (onboardingLogin.isEmpty() || onboardingLogin["qr"].toBool() ||
        onboardingLogin["deviceNotice"].toString() != notice) {
        qCritical() << "Onboarding SMS login missing deviceNotice" << onboardingLogin;
        return false;
    }
    hud.action("onboarding:login-cancel");
    hud.action("onboarding:finish");

    // 未声明 deviceNotice 的插件在手机号登录页保持原布局不变
    openProvider("plain-provider", "phone", {960, 540}, QStringLiteral("请输入短信验证码"));
    const auto plainEnterYs = findTexts(QStringLiteral("按 ENTER 登录"));
    const auto plainStatusYs = findTexts(QStringLiteral("请输入短信验证码"));
    if (!findTexts(QStringLiteral("5 台设备")).isEmpty() || plainEnterYs.isEmpty() ||
        plainStatusYs.isEmpty() || qAbs((plainStatusYs.first() - plainEnterYs.first()) - 68.) > 0.5) {
        qCritical() << "Plain provider SMS login layout shifted unexpectedly" << plainEnterYs
                    << plainStatusYs;
        return false;
    }
    return true;
}

bool runLoginInputChecks(const QString &root) {
    if (!checkLoginInput(root, "sms-code", {960, 540}) || !checkLoginInput(root, "phone", {960, 540}) ||
        !checkLoginInput(root, "sms-code", {393, 852}) || !checkLoginDeviceNotice(root)) {
        return false;
    }
#ifdef Q_OS_WIN
    return runIssue271ShellChecks(root);
#else
    return true;
#endif
}
