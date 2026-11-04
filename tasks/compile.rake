require 'rake/extensiontask'

gemspec = Gem::Specification.load(File.expand_path('../../yajl-ruby.gemspec', __FILE__))

Rake::ExtensionTask.new('yajl', gemspec) do |ext|
  ext.lib_dir = File.join 'lib', 'yajl'

  # clean compiled extension
  CLEAN.include "#{ext.lib_dir}/*.#{RbConfig::CONFIG['DLEXT']}"
end
Rake::Task[:spec].prerequisites << :compile
