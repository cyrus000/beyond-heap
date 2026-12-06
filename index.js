'use strict';

const path = require('node:path');
const addon = require(path.join(__dirname, 'build', 'Release', 'beyond_heap.node'));

module.exports = { BeyondMap: addon.BeyondMap };
