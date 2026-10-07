headers = []
if get_option('encoder')
    headers += ['faac.h']
endif
if get_option('decoder')
    headers += ['faad.h']
endif
if get_option('muxer')
    headers += ['faam.h']
endif
install_headers(headers)
