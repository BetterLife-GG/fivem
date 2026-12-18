files_project(_ROOTPATH .. '/components/citizen-server-impl/') {
	'include/state/**.h',
	'src/state/**.h',
	'src/state/**.cpp',
}

vpaths {
	["src/state/*"] = _ROOTPATH .. '/components/citizen-server-impl/src/state/**',
	["include/state/*"] = _ROOTPATH .. '/components/citizen-server-impl/include/state/**',
}

if not os.isfile(_ROOTPATH .. '/components/' .. project().name .. '/src/Component.cpp') then
	includedirs { _ROOTPATH .. '/components/citizen-server-state/include/' }

	files_project(_ROOTPATH .. '/components/citizen-server-state/') {
		'include/**.h',
		'src/**.h',
		'src/**.cpp',
	}
end

defines { 'COMPILING_STATE' }