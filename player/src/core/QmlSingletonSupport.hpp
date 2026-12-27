#pragma once

#include <QJSEngine>
#include <qqmlregistration.h>

class QQmlEngine;

// Zero-boilerplate glue for C++ QML singletons whose lifetime is owned by main().
// The class declares QML_SINGLETON/QML_NAMED_ELEMENT and expands this macro inside
// its public section. main() hands the stack object to the engine via setQmlInstance()
// before loading QML; create() returns it with CppOwnership so QML never deletes it.
#define LUMA_QML_SINGLETON_INSTANCE(ClassName)                                  \
    static void setQmlInstance(ClassName *inst) { s_qmlInstance = inst; }       \
    static ClassName *create(QQmlEngine *, QJSEngine *engine) {                 \
        Q_UNUSED(engine);                                                       \
        if (s_qmlInstance)                                                      \
            QJSEngine::setObjectOwnership(s_qmlInstance, QJSEngine::CppOwnership); \
        return s_qmlInstance;                                                   \
    }                                                                           \
    inline static ClassName *s_qmlInstance = nullptr;
