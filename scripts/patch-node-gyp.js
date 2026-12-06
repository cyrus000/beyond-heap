const fs = require('node:fs')
const path = require('node:path')

const installPath = path.join(
  __dirname,
  '..',
  'node_modules',
  'node-gyp',
  'lib',
  'install.js'
)

if (!fs.existsSync(installPath)) {
  process.exit(0)
}

const source = fs.readFileSync(installPath, 'utf8')
const oldCode = `            await pipeline(
              res.body,
              // content checksum
              new ShaSum((_, checksum) => {
                const filename = path.basename(release.tarballUrl).trim()
                contentShasums[filename] = checksum
                log.verbose('content checksum', filename, checksum)
              }),
              tar.extract({
                strip: 1,
                cwd: tarExtractDir,
                filter: isValid,
                onwarn
              })
            )`
const newCode = `            const checksum = new ShaSum((_, checksum) => {
              const filename = path.basename(release.tarballUrl).trim()
              contentShasums[filename] = checksum
              log.verbose('content checksum', filename, checksum)
            })
            const extraction = tar.extract({
              input: checksum,
              strip: 1,
              cwd: tarExtractDir,
              filter: isValid,
              onwarn
            })
            await pipeline(res.body, checksum)
            await extraction`

if (!source.includes(oldCode)) {
  if (source.includes(newCode)) {
    process.exit(0)
  }
  throw new Error('Could not apply the node-gyp tar compatibility patch')
}

fs.writeFileSync(installPath, source.replace(oldCode, newCode))
