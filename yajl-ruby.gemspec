require_relative 'lib/yajl/version'

Gem::Specification.new do |s|
  s.name = %q{yajl-ruby}
  s.version = Yajl::VERSION
  s.licenses = ["MIT", "BSD-3-Clause"] # BSD for the bundled YAJL
  s.authors = ["Brian Lopez", "Lloyd Hilaiel"]
  s.email = %q{seniorlopez@gmail.com}
  s.extensions = ["ext/yajl/extconf.rb"]
  s.files = Dir.chdir(__dir__) do
    Dir["ext/**/*.{c,h,rb}", "lib/**/*.rb", "CHANGELOG.md", "LICENSE", "README.md"]
  end
  s.homepage = %q{https://github.com/brianmario/yajl-ruby}
  s.metadata = {
    "bug_tracker_uri" => "https://github.com/brianmario/yajl-ruby/issues",
    "changelog_uri" => "https://github.com/brianmario/yajl-ruby/blob/master/CHANGELOG.md",
    "documentation_uri" => "https://www.rubydoc.info/gems/yajl-ruby",
    "rubygems_mfa_required" => "true",
    "source_code_uri" => "https://github.com/brianmario/yajl-ruby",
  }
  s.require_paths = ["lib"]
  s.summary = %q{Ruby C bindings to the excellent Yajl JSON stream-based parser library.}
  s.required_ruby_version = ">= 2.6.0"

  # tests
  s.add_development_dependency 'rake-compiler'
  s.add_development_dependency 'rspec'
  # benchmarks
  s.add_development_dependency 'activesupport'
  s.add_development_dependency 'benchmark'
  s.add_development_dependency 'json'
  s.add_development_dependency "benchmark-memory"
end
