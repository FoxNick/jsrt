// drpy2 引擎加载 + 真实源 init/search 验证（jsrt 运行时）
import fs from 'fs';
import drpy from './public/drpy/drpy2.min.js';

console.log('drpy2 engine loaded, keys:', Object.keys(drpy).join(','));

// 加载一个真实 dr2 源
const srcPath = process.argv[2] || './public/drpy/可可影视[优].js';
const code = fs.readFileSync(srcPath, 'utf8');
console.log('source bytes:', code.length);

try {
  const rule = drpy.init(code);
  console.log('init ok, rule.title:', rule && rule.title, 'host:', rule && rule.host);
  const wd = process.argv[3] || '斗罗';
  const res = await drpy.search(wd, false, 1);
  console.log('search result type:', typeof res, Array.isArray(res) ? ('list len=' + res.length) : '');
  if (Array.isArray(res) && res.length) console.log('first item:', JSON.stringify(res[0]).slice(0, 300));
} catch (e) {
  console.log('ERROR:', e && e.message, '\n', e && e.stack);
}
