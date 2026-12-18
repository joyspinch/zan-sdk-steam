# Zan.Sdk.Steam 测试

在本仓根目录执行。需要 Python 3.10+ 及 Zan 编译器。`--deps` 指向可信的依赖包仓库父目录，也可使用当前项目 `.zan-packages/` 中的依赖。测试没有自动下载步骤。

```powershell
python -B tests/run.py --list
python -B tests/run.py --zanc ../../zan-lang/build/zanc.exe --deps .. platform_sdk_hardening
```

省略用例名会运行当前平台清单内的所有用例。`--det` 单独比较两次 LLVM IR 输出。标准库默认取自编译器上级目录的 `stdlib`，可用 `--stdlib` 指定。引用 Zan 模板和工具的用例需 `--sdk` 指向 zan-lang 源码目录。MVC 生成用例还需要编译器同目录的 `zan-mvc`。单独的性能、原生平台或外部服务测试按各自脚本运行。

`cases.json` 保存用例、编译选项和金样路径。执行产物位于 `build/cases/`，依赖记录为同名 `.deps`。`tests/` 下原有迁移用例来自 joyspinch/zan-lang 54597c9866。
