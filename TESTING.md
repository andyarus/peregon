# Проверки «Перегона»

Установите [зависимости сборки](README.md#как-собрать) и psutil
(`python -m pip install psutil==7.2.2` в виртуальном окружении).
Для Windows откройте терминал разработчика Visual Studio с Qt в PATH.
На Linux задайте Qt6_ROOT. Выберите новый каталог для каждого запуска.

## Весь цикл на локальном эмуляторе

В Linux выполните из корня репозитория

```bash
bash tools/check.sh --output ../checks-38
```

В Windows выполните в PowerShell

```powershell
python tools/check.py --output ..\checks-38
```

Команды используют [один сценарий](tools/check.py). Он собирает Release,
проверяет утилиты Python, запускает CTest с отказами, пять проб очереди
SQLite и [30-минутное измерение](PERFORMANCE.md). Для пробного запуска
можно добавить `--seconds 10`. Такой отчёт помечен `smoke` и для T-27
не подходит. Seed длительной серии меняется через `--seed`, у профилей
CTest он закреплён на 38. Иной план можно запустить [отдельно](FAULT_INJECTION.md).

После ошибки сборки проверка останавливается. После ошибки теста собираются
и остальные результаты. Успех требует кода выхода 0 и `passed: true`
в `summary.json`. В корне отчёта остаются журналы шагов, в
`build/Testing/ctest.xml` — JUnit, в `build/fault-report` — план, факты и
сводка, в `soak` — исходные измерения. Для точных замеров исключите
параллельные сборки и запись экрана. Чистые настольные ОС проверяют отдельно.

## Матрица проверок

| Требование | Проверка | Признак ошибки |
|---|---|---|
| FR-17, T-23 | 14 [GoogleTest](tests/link_quality_test.cpp), [история TDD](TDD.md) | Изменение базы после отказа, повторный обрыв, неверная сумма или граница окна |
| FR-18, T-24 | `panel.quality`, `http.server`, `fault.validators` | Расхождение с моделью, неверный метод, наложение подписей, потеря значения при экспорте |
| FR-19, T-25 | `fault.lab`, `fault.validators` | Хотя бы одно несовпадение в 14 профилях, отсутствие ответа или наблюдения |
| NFR-07, T-26 | [CI](.github/workflows/ci.yml), [анализ](tools/quality.sh) | Пропущенный тест, сообщение анализатора, отсутствие исходника в отчёте или покрытие ниже 85 % |
| NFR-08, T-27 | `soak.validators`, [длительный прогон](tools/soak.py), `queue_acceptance_test` | Неполный план, таймаут, незапланированная потеря, расхождение с SQLite |

Приёмка симулятора T-10 требует два полных повтора каждого сценария.
Если один из повторов прервался, отчёт указывает сеанс и причину.
Сравнение двух неполных трасс не выполняется.

В стандартной сборке с Qt зарегистрирована 41 проверка. Fast выполняет
36, Full добавляет `simulator.acceptance`, `probe.outage`, `panel.services`,
`panel.selection` и `fault.lab`. В сборке без Qt остаются 23 проверки.
Скрипт CI [проверяет состав JUnit](tools/run_tests.py), включая параметры
GoogleTest. Если вы намеренно отключили GoogleTest, используйте CTest
напрямую. Сокращённый набор для приёмки не подходит.

## Инструментированные сборки Linux

В CI Full на Linux включены ASan и UBSan. В Windows Server собирается
Release. Артефакты сборок требуют библиотек Qt той же платформы, конфигурации
и версии. Воспроизведение полной проверки Linux из Bash

```bash
export QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software
flags="-fsanitize=address,undefined -fno-omit-frame-pointer"
CFLAGS="$flags" CXXFLAGS="$flags" cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug
cmake --build build-san --parallel 2
UBSAN_OPTIONS=halt_on_error=1 python3 tools/run_tests.py build-san --config Debug
```

Дополнительные проверки запускаются независимо. Нужны GCC и gcov для
покрытия, сборка с поддержкой TSan для проверки гонок и отдельные каталоги.

```bash
python3 -m pip install clang-format==23.1.8 clang-tidy==23.1.7 gcovr==8.9
bash tools/quality.sh static build-static
bash tools/quality.sh coverage build-coverage
CC=clang CXX=clang++ bash tools/quality.sh tsan build-tsan
```

Анализатор Clang проверяет реализации ядра и оба новых тестовых файла C++.
Формат проверяется на новых файлах C++. Для покрытия учитываются уникальные
исполняемые строки всех файлов `.c` и `.cpp` внутри `core`. Заголовки
и Qt в знаменатель не входят. Фильтр проверяет полноту списка файлов
и сравнивает целые числа до округления. TSan запускается для ядра без Qt.
Эта проверка не подтверждает отсутствие гонок в потоках HTTP и SQLite.
