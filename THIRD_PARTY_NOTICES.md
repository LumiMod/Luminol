# 第三方组件与代码来源声明

本仓库包含以下第三方项目的版权材料或衍生使用。各组件版权归其原作者所有，并按下列许可提供。

## S5 Unlocker

本仓库的 `plugins/nroff_inc/nroff_core.h`（以及由此构建的 `nroff.s5p` 和合并版 `v_patch.s5p`）使用 S5 Unlocker 公开的 S5 V2.90 `PB2.tables.CINEMA_U16` 地址/值表，共 6 个站点、12 个半字；Luminol 侧的实现代码为独立重写。

- 来源：S5 Unlocker v2.3
- 项目：https://github.com/rileydeacon/s5-unlocker
- 使用部分：`PB2.tables.CINEMA_U16` 中与 0% NR / Sharpening 相关的 6 个地址、12 个半字
- 版权：Copyright (c) 2026 Riley Deacon (rileydeacon.com)

```text
MIT License

Copyright (c) 2026 Riley Deacon (rileydeacon.com)

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

S5 Unlocker 是独立的社区项目，与 Panasonic 无关联；本项目也不代表 S5 Unlocker 作者对本项目的背书。

## Lightbulb

本仓库仅借鉴 Lightbulb 的产品思路与安全方法，未复制其代码。Lightbulb 使用 GPL-2.0-or-later；如果未来引入其代码，必须按 GPL 条款处理。
