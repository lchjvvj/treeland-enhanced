// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
#version 440
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform Clear {
    vec4 color;
};
void main()
{
    fragColor = color;
}
