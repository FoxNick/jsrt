import {cheerio, 模板, CryptoJS, TextEncoder, TextDecoder, JSON5, pako} from './public/dist/drpy-core-lite.min.js';
console.log('core-lite ok:', typeof cheerio, typeof 模板, typeof CryptoJS, typeof TextEncoder, typeof TextDecoder, typeof JSON5, typeof pako);
const $ = cheerio.load('<div class="t">hello</div>');
console.log('cheerio:', $('.t').text());
console.log('md5:', CryptoJS.MD5('abc').toString());
