#!/usr/bin/env node

const { createVSIX } = require('@vscode/vsce');
const fs = require('fs');
const path = require('path');

const extensionRoot = path.join(__dirname, '..');

const PLATFORMS = {
		'win32-x64':    { exe: 'vellum-lsp.exe', copyDlls: true },
		'darwin-arm64': { exe: 'vellum-lsp',     copyDlls: false },
		'linux-x64':    { exe: 'vellum-lsp',     copyDlls: false },
	};

function parseArgs(argv) {
	const entries = [];
	let i = 0;

	while (i < argv.length) {
		const arg = argv[i];
		if (arg === '--platform' || arg === '-p') {
			const platform = argv[++i];
			if (!platform) fail('Missing value for --platform');
			if (!PLATFORMS[platform]) {
				fail(`Unknown platform: ${platform}. Supported: ${Object.keys(PLATFORMS).join(', ')}`);
			}
			const pathVal = argv[++i];
			if (!pathVal || pathVal.startsWith('--')) {
				fail(`Missing path after --platform ${platform}`);
			}
			entries.push({ platform, serverPath: path.resolve(pathVal) });
		} else if (arg === '--help' || arg === '-h') {
			printHelp();
			process.exit(0);
		} else {
			fail(`Unknown argument: ${arg}`);
		}
		i++;
	}

	if (entries.length === 0) {
		fail('At least one --platform / path pair is required.');
	}

	return entries;
}

function printHelp() {
	console.log(`Usage: node scripts/package.js [options]

Stages vellum-lsp binaries into server/<platform>/, packages a VSIX,
then removes the staged servers. At least one --platform pair is required.

Options:
  --platform <name> <path>                 Stage a server binary for a platform.
                                            Repeat for multiple platforms.
                                            Supported platforms: ${Object.keys(PLATFORMS).join(', ')}
  --help, -h                               Show this help

Examples:
  # Windows + macOS ARM
  node scripts/package.js \
    --platform win32-x64 ../bin/vellum-lsp/vellum-lsp.exe \
    --platform darwin-arm64 ../bin/vellum-lsp/vellum-lsp
`);
}

function fail(message) {
	console.error(`package.js: ${message}`);
	process.exit(1);
}

function stageEntry(entry) {
	const { platform, serverPath } = entry;
	if (!fs.existsSync(serverPath)) {
		fail(
			`vellum-lsp executable not found at: ${serverPath}\n` +
			'Build the Release target first, e.g. cmake --build build --config Release',
		);
	}

	const cfg = PLATFORMS[platform];
	const stagedDir = path.join(extensionRoot, 'server', platform);
	const stagedExe = path.join(stagedDir, cfg.exe);

	fs.mkdirSync(stagedDir, { recursive: true });
	fs.copyFileSync(serverPath, stagedExe);

	// Artifact transfers strip executable bits; restore them on non-Windows
	if (!cfg.copyDlls) {
		fs.chmodSync(stagedExe, 0o755);
	}

	if (cfg.copyDlls) {
		const serverDir = path.dirname(serverPath);
		for (const name of fs.readdirSync(serverDir)) {
			if (!name.toLowerCase().endsWith('.dll')) {
				continue;
			}
			const src = path.join(serverDir, name);
			if (fs.statSync(src).isFile()) {
				fs.copyFileSync(src, path.join(stagedDir, name));
			}
		}
	}

	console.log(`Staged server: ${platform} → ${stagedExe}`);
}

function readVersion() {
	const manifest = JSON.parse(
		fs.readFileSync(path.join(extensionRoot, 'package.json'), 'utf8'),
	);
	return manifest.version;
}

async function runVsce(version) {
	const distDir = path.join(extensionRoot, 'dist');
	fs.mkdirSync(distDir, { recursive: true });
	const outFile = path.join(distDir, `vellum-${version}.vsix`);

	await createVSIX({ cwd: extensionRoot, packagePath: outFile });

	console.log(`Created ${outFile}`);
}

function cleanStagedServer() {
	fs.rmSync(path.join(extensionRoot, 'server'), { recursive: true, force: true });
	console.log('Removed staged server/ directory');
}

const entries = parseArgs(process.argv.slice(2));

(async () => {
	try {
		// Start fresh
		fs.rmSync(path.join(extensionRoot, 'server'), { recursive: true, force: true });

		for (const entry of entries) {
			stageEntry(entry);
		}

		const version = readVersion();
		await runVsce(version);
	} finally {
		cleanStagedServer();
	}
})().catch((err) => {
	console.error(err);
	process.exit(1);
});