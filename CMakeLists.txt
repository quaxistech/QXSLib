# ============================================================
# QXSLib — универсальная библиотека C++23.
# ============================================================

cmake_minimum_required(VERSION 3.28)

project(
    QXSLib
    VERSION 0.1.0
    LANGUAGES CXX
)

# ============================================================
# Параметры сборки библиотеки.
# ============================================================

# При самостоятельной сборке QXSLib тесты включены.
#
# Если библиотека подключена к другому проекту,
# её собственные тесты по умолчанию не собираются.
option(
    QXSLIB_BUILD_TESTS
    "Build QXSLib tests"
    ${PROJECT_IS_TOP_LEVEL}
)

# ============================================================
# Основное ядро библиотеки.
# ============================================================

# Создаём статическую библиотеку qxs_core.
add_library(
    qxs_core
    STATIC
        src/core/version.cpp
)

# Создаём альтернативное имя цели.
#
# Другие проекты будут подключать библиотеку
# под именем QXS::core.
add_library(
    QXS::core
    ALIAS
    qxs_core
)

# Требуем поддержку C++23.
#
# PUBLIC означает, что требование передаётся
# компонентам, использующим нашу библиотеку.
target_compile_features(
    qxs_core
    PUBLIC
        cxx_std_23
)

# Настраиваем свойства конкретной цели.
#
# Не изменяем глобальные настройки приложения,
# которое будет использовать QXSLib.
set_target_properties(
    qxs_core
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
        POSITION_INDEPENDENT_CODE ON
)

# Указываем расположение публичных заголовков.
#
# BUILD_INTERFACE применяется при использовании
# библиотеки непосредственно из исходного проекта.
target_include_directories(
    qxs_core
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)

# Передаём версию из CMake в реализацию C++.
target_compile_definitions(
    qxs_core
    PRIVATE
        QXS_LIB_VERSION="${PROJECT_VERSION}"
)

# ============================================================
# Предупреждения компилятора.
# ============================================================

# Предупреждения относятся только к нашему коду
# и не навязываются использующим библиотеку проектам.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

    target_compile_options(
        qxs_core
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wshadow
    )

endif()

# ============================================================
# Автоматическое тестирование.
# ============================================================

if(QXSLIB_BUILD_TESTS)

    enable_testing()

    # Создаём тестовое приложение.
    add_executable(
        qxs_core_test
        tests/unit/core_test.cpp
    )

    # Подключаем библиотеку так же,
    # как её будут подключать другие проекты.
    target_link_libraries(
        qxs_core_test
        PRIVATE
            QXS::core
    )

    set_target_properties(
        qxs_core_test
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_SCAN_FOR_MODULES OFF
    )

    # Регистрируем тест в CTest.
    add_test(
        NAME qxslib.core
        COMMAND qxs_core_test
    )

endif()
