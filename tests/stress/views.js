"use strict";

// A modular view registry loads a fixed, trusted wrapper in a lexical scope.
// The wrapper closes over each module's own prefix and mutable sequence.
function loadFormatter(prefix) {
    let sequence = 0;
    const exports = {};
    const install = eval("(function (exports) {" +
        "exports.format = (label) => prefix + (++sequence) + ':' + label;" +
        "})");
    install(exports);
    return exports.format;
}

class ListView {
    constructor(format) {
        this.format = format;
    }
    render(model) {
        const visible = model.filter(item => !item.hidden);
        return visible.map(({ id, profile, tags }) => {
            const name = profile?.name?.trim() || "guest";
            const text = this.format(name);
            return "[" + id + "] " + text + " (" + tags.join(",") + ")";
        }).join("\n");
    }
}

function pageData(page) {
    return Array.from({ length: 48 }, (_, i) => {
        const id = page * 48 + i;
        const item = { id, tags: ["new", "p" + (id % 5)] };
        if (id % 3) item.profile = { name: " user" + (id % 97) + " " };
        if (id % 13 === 0) item.hidden = true;
        return item;
    });
}

function fingerprint(text) {
    let code = 0;
    for (let i = 0; i < text.length; i++)
        code = (Math.imul(code, 31) + text.charCodeAt(i)) | 0;
    return code;
}

const checkpoints = [];
let bytes = 0, hash = 0;
for (let index = 0; index < 256; ++index) {
    const view = new ListView(loadFormatter("m" + index + "/"));
    for (let p = 0; p < 4; ++p) {
        const rendered = view.render(pageData(index * 4 + p));
        bytes += rendered.length;
        hash = (hash + fingerprint(rendered)) | 0;
    }
    if ((index + 1) % 32 === 0) checkpoints.push(hash);
}
console.log(JSON.stringify({ bytes, checkpoints }));
